// SPDX-License-Identifier: MIT
//
// A model that is somewhere else.
//
// An expert does not have to be a file on this machine. It can be Claude, or
// GPT, or Gemini, or whatever a hosting company is serving this month -- asked
// over HTTPS, answered a piece at a time, and held to the same contract a
// local model is: here is the conversation, tell me what you say.
//
// Two wire formats are spoken, because two is how many there are. Anthropic's
// Messages API is one. The other is the chat-completions shape OpenAI defined
// and everybody else copied, which is why one implementation reaches OpenAI,
// Gemini, DeepSeek, Kimi, Cloudflare, OpenRouter and a llama.cpp server on the
// next machine over.
//
// What this does *not* do is pretend the far end is uniform. Providers differ
// in which request fields they accept, and the differences are not published
// anywhere a program can read. So a request is sent in full, and when a
// provider answers 400 naming a field it will not take, that field is dropped
// and the request is sent again -- once, remembered for the session. See
// Quirks. The alternative is a table of model names that is out of date the
// week it is written.
//
// Everything here leaves the machine. That is the one thing about it that
// matters more than how it works, and it is why a provider has to be added by
// hand and a seat has to be pointed at it by hand: see config.hpp, Provider.
#pragma once

#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "crucible/config/config.hpp"
#include "crucible/llm/chat_model.hpp"
#include "crucible/llm/spend.hpp"

namespace crucible::remote {

/// What is known about one model at one provider. Asked for, not configured.
///
/// Anthropic's Models API says the most: how big the context is and which
/// features a model takes. Of the rest, those whose models API says how long
/// a context is (OpenRouter, Groq, Mistral, Together, Gemini's own) are read
/// for that; everything else stays "unknown", and the request is shaped by
/// what the provider turns out to accept.
struct ModelFacts {
    int  context_tokens    = 0;      ///< 0 when unknown
    int  max_output        = 0;      ///< 0 when unknown
    bool adaptive_thinking = false;  ///< takes thinking: {type: "adaptive"}
    bool effort            = false;  ///< takes an effort: Claude's output_config.effort,
                                     ///< or reasoning_effort at a door that takes one
                                     ///< for every model, as Gemini's does
    bool server_fallback   = false;  ///< can re-run a declined request on another model

    // What Anthropic's Models API says of thinking beyond adaptive.
    bool thinking_off      = false;  ///< takes thinking: {type: "disabled"}
    bool between_tools     = false;  ///< takes thinking: {type: "between_tools"}
    bool thinking_budget   = false;  ///< takes thinking: {type: "enabled", budget_tokens}

    /// The levels it takes and its thinking, from the same answer. Its
    /// `source` is "provider" when the Models API said so, and "template"
    /// for a model served on this machine whose own template was read.
    reasoning::Profile reasoning;

    /// Set when the answer came from Anthropic's Models API, rather than
    /// nothing being known.
    bool described = false;
};

/// What a provider turned out not to accept.
///
/// Each one is set by a 400 that named the field, and each removes that field
/// from every later request to the same model. They only ever go from false to
/// true: a provider that rejected a field once is not asked again.
struct Quirks {
    // The chat-completions shape.
    bool no_sampling       = false;  ///< rejects temperature / top_p, or is
                                     ///< asked to be left without them: Gemini
    bool completion_tokens = false;  ///< wants max_completion_tokens, not max_tokens
    bool no_stream_usage   = false;  ///< rejects stream_options
    bool no_images         = false;  ///< a text-only model: pictures are refused
    bool always_max_tokens = false;  ///< says a limit even for "until it stops":
                                     ///< a server whose own default is short
    bool local_sampling    = false;  ///< a server on this machine, given top_k,
                                     ///< min_p and the repetition penalty too
    bool one_penalty       = false;  ///< takes that penalty by one of its names
                                     ///< and refuses the rest: MAX
    bool effort_switches   = false;  ///< hears no switch for thinking but the
                                     ///< effort "none": Ollama
    bool same_lots         = false;  ///< writes the same reply to the same prompt
                                     ///< unless told where to start: LiteRT-LM

    // The Messages shape, through a gateway that is not Anthropic's own.
    bool no_fallbacks     = false;
    bool no_cache_control = false;
    bool no_thinking      = false;

    // Either: Claude's output_config through a gateway, or reasoning_effort
    // to a Gemini model that does not think.
    bool no_effort        = false;

    /// The efforts a provider said it takes, when it refused one and listed
    /// them: "Supported values are: 'low', 'medium', and 'high'". In the
    /// scale's order. Empty until one was refused. Unlike the rest, this is
    /// what was learned rather than a switch.
    std::vector<std::string> efforts;

    /// The provider refused "none" as an effort: thinking stays on there.
    bool no_none          = false;

    /// The provider refused the field that switches thinking on or off:
    /// DeepSeek's `thinking`, a local server's `chat_template_kwargs`.
    bool no_think_switch  = false;

    // A server on this machine, asked with tools on offer (Client::open_chat).
    bool no_tools         = false;  ///< refused them: Ollama, of a model it
                                    ///< knows no tools for
    bool bare_calls       = false;  ///< is told of none: the model is, and its
                                    ///< calls are read here. See bare_calls.hpp
    bool calls_in_words   = false;  ///< its template leaves out the calls the
                                    ///< model made: see leaves_calls_out
    bool for_work_only    = false;  ///< its model turns a question down when it
                                    ///< has tools: see turns_questions_down
    bool no_named_tool    = false;  ///< refused to be held to one of them
    bool tools_apart      = false;  ///< its template is told to keep them out
                                    ///< of the question: see kToolsInQuestion
};

/// Hands out the model behind a seat, and stops the requests that should stop.
///
/// One per engine, and asked from several threads: the chat's and the API
/// server's. It remembers what it has learned about each model for as
/// long as the providers stay the same, so the question "what can this model
/// do" is asked once rather than before every prompt.
class Hub {
public:
    /// `spend_file` keeps the month's totals; see spend.hpp.
    explicit Hub(std::filesystem::path spend_file = {});
    ~Hub();
    Hub(const Hub&)            = delete;
    Hub& operator=(const Hub&) = delete;

    /// The model `params` names. Null, with `error` saying why, when the
    /// provider it names is not one that has been added.
    ///
    /// The pointer is good for as long as the hub is: a provider change
    /// retires the clients it replaces rather than destroying them, because
    /// a turn may be halfway through a request on one.
    ChatModel* model(const ModelParams& params, std::string& error);

    /// A model served on this machine by one of the runtimes in
    /// runner/catalog.hpp, which all speak the chat-completions API.
    struct LocalServer {
        std::string           base_url;                      ///< "http://127.0.0.1:1234/v1"
        std::string           id         = "mlx";            ///< the runtime, and what it is
        std::string           name       = "MLX";            ///< called when something fails
        std::string           model_name = "default_model";  ///< what a request calls the model
        std::filesystem::path model;             ///< the file or folder it serves
        int                   context_tokens = 0;            ///< what it was given
        bool                  wants_limit    = true;    ///< see runner::Runner, for these five
        bool                  plain_sampling = false;
        bool                  off_is_none    = false;
        bool                  same_lots      = false;
        std::string           counts;
        bool                  tools          = false;   ///< see runner::Command, for these two
        bool                  lines          = false;
    };

    /// The model such a server serves. Text only, with the context it was
    /// given rather than the 128k assumed of a provider that will not say,
    /// and asked one request at a time: it is one model in one memory. The
    /// model's own template says what effort and thinking it takes
    /// (reasoning::of_local_model), and whether it speaks_tools.
    ChatModel* local_server(const LocalServer& server);

    /// Take the provider list from `config`. What was learned about their
    /// models is kept unless the providers themselves changed.
    void adopt(const Config& config);

    /// What each provider's models have been asked, and what is left of
    /// their rate limits. See spend.hpp.
    std::vector<spend::Model> spending() const;

    /// Stop every request in flight whose cancel switch is on, and any that
    /// was made without one. Safe from any thread -- which is the point: the
    /// thread reading an answer is blocked on the next line of it, and Stop
    /// is pressed somewhere else. Set the switch first, then call this.
    void interrupt();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// The models `provider` offers, asked live and sorted.
///
/// For the picker. Empty with `error` set when the provider could not be
/// reached or would not say -- some do not list, and a model can still be
/// named by hand.
std::vector<std::string> list_models(const Provider& provider, std::string& error);

/// What the box can offer for `model` at `provider`: its effort levels and
/// whether its thinking can be switched. Anthropic's Models API is asked for
/// each model and an answer kept for the session, by the key it was asked
/// with. Every other provider's model is known by its name
/// (reasoning::from_name). `settled` is false when there was no answer to
/// keep (no key yet, a key refused, a rate limit, a provider having trouble,
/// the network), and the question is worth asking again. Any thread, and it
/// blocks for the one request at most.
reasoning::Profile provider_profile(const Provider& provider, std::string_view model, bool& settled);

// --- exposed for the tests -------------------------------------------------
//
// Everything below is a pure function of its arguments. The part of this file
// that can be wrong without a network is exactly the part that turns a
// conversation into a request and a line of a stream back into text, and that
// is the part worth pinning down.

namespace detail {

/// What is sent when a reply may run "until the model stops" and the stream is
/// what keeps the connection from timing out. Capped by what the model itself
/// allows, when that is known.
inline constexpr int kUnboundedReply = 64000;

/// The context assumed for a model that will not say what it has and is not
/// one known by name (see known_context). Large on purpose: guessing small
/// drops history that would have fit, and guessing large costs one request
/// the provider refuses in plain words.
inline constexpr int kAssumedContext = 128000;

/// The context of a well-known model whose provider does not say, by its
/// id ("gpt-4.1-mini", "openai/gpt-4o"), or 0 when it is not one of them.
int known_context(std::string_view model);

/// Where to ask what `model` is: Anthropic's entry for it, Gemini's own
/// (its chat-completions door lists no sizes), or everybody else's listing.
std::string facts_url(const Provider& provider, std::string_view model);

/// What a model listing says about `model`, or what one model's own entry
/// says when that is the answer. Only the context is read.
ModelFacts facts_from_listing(std::string_view body, std::string_view model);

/// The body of a Messages API request.
std::string anthropic_body(std::string_view model, const ChatRequest& request,
                           const ModelFacts& facts, const Quirks& quirks);

/// The body of a chat-completions request. `endpoint` is where it goes,
/// which decides how thinking is switched there: DeepSeek and OpenRouter
/// each have a field of their own, and a server on your own network is told
/// through the model's template. `offered`, when given, has the messages in
/// place of the request's, and the tools.
std::string openai_body(std::string_view model, const ChatRequest& request,
                        const ModelFacts& facts, const Quirks& quirks, std::string_view endpoint = {},
                        const OpenChat* offered = nullptr);

/// What a model at a provider takes, as the request would be shaped: what
/// the Models API said of a Claude, what is known of the rest by name, and
/// in either case what the provider has refused since.
reasoning::Profile profile_of(std::string_view kind, std::string_view endpoint, std::string_view model,
                              const ModelFacts& facts, const Quirks& quirks);

/// How many tokens of thinking a Claude that takes a budget rather than an
/// effort is given for `level`, kept under `limit`, the reply's whole cap.
int thinking_budget(std::string_view level, int limit);

/// One model's part of a request that more than one model ran: the one asked,
/// which declined, and the one that answered in its place. Each is billed
/// apart, at its own model's rates.
struct Attempt {
    std::string model;
    bool fallback      = false;  ///< ran in place of the model asked
    int  input_tokens  = 0;      ///< read fresh
    int  output_tokens = 0;
    int  cache_read    = 0;
    int  cache_write   = 0;
};

/// A call to a tool, or the next piece of one: which of the reply's it is,
/// and what more there is of it.
struct CallPiece {
    int         index = 0;
    std::string id;
    std::string name;
    std::string arguments;
};

/// One event out of a stream, reduced to what the caller does with it.
struct Event {
    std::string text;        ///< more of the answer
    std::string reasoning;   ///< more of the reasoning
    std::vector<CallPiece> calls;   ///< more of the calls it makes
    std::string stop;        ///< why it stopped, in the provider's own word
    std::string detail;      ///< what it said about stopping, when it said anything
    std::string error;       ///< the stream reported a failure

    /// More of a model's own words declining, which OpenAI's models put in a
    /// field beside the answer rather than in it.
    std::string refusal;

    /// A model to ask instead, which a refusal names when the provider could
    /// not hand the request on to it itself.
    std::string recommended;

    /// A hand-over: `declined` would not answer, and `takes_over` carries on
    /// in its place. Whether that one answered is only known at the end.
    std::string declined;
    std::string takes_over;

    /// Every model that ran, when more than one did or one ran in place of
    /// the model asked. Empty otherwise: the token counts below say it all.
    std::vector<Attempt> attempts;

    int  input_tokens  = -1; ///< the whole prompt, cached or not; -1 when this event did not say
    int  output_tokens = -1;
    int  thought       = -1; ///< of output_tokens, the ones it thought with
    int  cache_read    = -1; ///< of input_tokens, read from the provider's cache
    int  cache_write   = -1; ///< of input_tokens, written to it
    bool done          = false;

    /// A block of the reply started: the model is writing now, whether or not
    /// any of it is shown yet. A thinking block's summary arrives only once
    /// the thinking is over, and the thinking is counted in the output.
    bool begun         = false;
};

/// Read one `data:` payload of a Messages stream.
Event parse_anthropic(std::string_view data);

/// Read one `data:` payload of a chat-completions stream.
Event parse_openai(std::string_view data);

/// Read a reply that came whole rather than as a stream, as the events the
/// stream would have carried. `kind` is the provider's, "anthropic" or not.
/// Empty when `body` is not a reply.
std::vector<Event> parse_reply(std::string_view kind, std::string_view body);

/// Whether a stop reason says the answer was withheld rather than finished:
/// the model, or a filter in front of it, declined.
bool withheld(std::string_view stop);

/// Whether a refusal says the prompt, or the prompt and the longest reply
/// allowed together, do not fit the model's context.
bool over_context(std::string_view message);

/// Whether a refusal says that the model, or the server as it was started,
/// takes no tools at all, rather than what was wrong with the ones offered.
bool takes_no_tools(std::string_view message);

/// The function whose call a server found cut off when it came to read what
/// the call was given, by what it said of that, or empty. Ollama says so
/// rather than that the reply was cut short.
std::string unfinished_call(std::string_view message);

/// Whether an error in the middle of a reply is of what the model wrote, which
/// the server could not read as a call, and not of the request.
bool gave_up_on_reply(std::string_view message);

/// The function that a call names `name`, as the tools of `asked` have it.
/// gpt-oss writes a call's header as `to=functions.write_file <|constrain|>json`
/// and sometimes without the space, and a server can leave what stands around
/// the name on it, as "write_filejson". Any other name is left as it is.
std::string function_called(std::string_view name, const OpenChat& asked);

/// The largest number in `message`. In a refusal that says a prompt does not
/// fit that is how long it is: the other one said is the context's.
int largest_number(std::string_view message);

/// How much of a reply's time went into writing it. `whole` is from the
/// question to the end, and `seen` from the first of it that was shown. Of its
/// `tokens`, `hidden` were thought before that by a model that does not show
/// its thinking and counts it: as fast as the rest, as far as can be told. One
/// that came in a few large `pieces` was written before any of it was seen.
/// 0 for a reply too short to say.
double writing_ms(double whole, double seen, int tokens, int hidden, int pieces);

/// Learn from a refused request. True when `quirks` changed, which is the
/// signal that sending it again is worth doing.
bool adapt(Quirks& quirks, std::string_view kind, std::string_view message);

/// The sentence inside a provider's error payload. They do not agree on where
/// it goes, so this looks in every place one of them has put it.
std::string error_message(std::string_view body);

/// What Anthropic's Models API says about a model.
ModelFacts facts_from_model(std::string_view body);

/// The ids out of a model listing, either provider's.
std::vector<std::string> model_ids(std::string_view body);

/// About how many tokens a tokenizer that is somewhere else makes of `text`.
/// High rather than low; see ChatModel::prompt_tokens.
int estimate_text(std::string_view text);

/// The same for a prompt.
int estimate_tokens(const std::vector<ChatMessage>& messages);

/// The same for a prompt with tools on offer, which are in none of its messages.
int estimate_offered(const OpenChat& asked);

}  // namespace detail

}  // namespace crucible::remote
