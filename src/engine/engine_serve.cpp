// SPDX-License-Identifier: MIT
//
// What the API server answers with. See serve/server.hpp for the server.
//
// The delegator, one model on this machine, or a provider's model, held the
// way a seat holds one. A model from the models folder goes through
// hold_model like any expert: the host plans its memory, its load holds the
// runtimes still, a lease keeps it while a request has it, and between
// requests it is nobody's, so Eject and a seat that needs the room free it
// like anything else not in use. The delegator is the one the chat routes
// with, answered with under the models' lock as delegator.generate is: it is
// never freed under a request, and a route waits its turn behind one rather
// than the other way round. It answers in a context of its own (see
// ModelHost::router_for_serving), so routing keeps the prompts it has read.
//
// A model on this machine answers in OpenAI's own shape -- tools, calls and
// their results, a schema for the answer, pictures -- through its own chat
// template (see LoadedModel::open_chat). One on another runtime takes tools
// too, where the runtime reads its calls, and is otherwise asked as the chat
// asks it, as a provider's is: text and pictures. A GGUF with another runtime
// chosen for it is still llama.cpp's for the rest.
//
// The chat goes on all the while. A request waits for whoever has the model,
// and says what it waits for; nothing the app is doing waits on a request
// longer than the model takes to answer it.
#include "crucible/engine/engine.hpp"

#include <algorithm>
#include <chrono>
#include <thread>

#include "crucible/config/paths.hpp"
#include "crucible/llm/mlx_model.hpp"
#include "crucible/llm/model_catalog.hpp"
#include "crucible/llm/response_filter.hpp"
#include "crucible/runner/catalog.hpp"
#include "crucible/runner/format.hpp"

namespace crucible {
namespace {

/// Whether the conversation has a call in it, or a call's result: a turn
/// only a chat template can write.
bool has_tool_turns(const nlohmann::json& chat) {
    if (!chat.is_array()) {
        return false;
    }
    for (const nlohmann::json& message : chat) {
        if (message.value("role", std::string()) == "tool" || message.contains("tool_calls")) {
            return true;
        }
    }
    return false;
}

/// Whether what is asked takes the model's own chat template: tools it may
/// call, the calls and results of a conversation, an answer held to a schema.
bool wants_template(const serve::Ask& ask) {
    return (!ask.tools.is_null() && ask.tool_choice != "none") || has_tool_turns(ask.chat) || !ask.schema.empty();
}

bool has_pictures(const serve::Ask& ask) {
    return std::any_of(ask.messages.begin(), ask.messages.end(),
                       [](const ChatMessage& message) { return !message.images.empty(); });
}

}  // namespace

std::string Engine::served_file(const Config& config) {
    if (!config.server.provider.empty()) {
        return {};   // a provider's model: nothing here to load
    }
    if (config.server.model.empty()) {
        return config.router.model.empty() ? std::string() : config.router.path;
    }
    return resolve_model_ref(config.resolved_models_dir(), config.server.model).string();
}

bool Engine::serves_delegator(const Config& config) {
    // An MLX delegator is answered with as any MLX model from the folder is,
    // by MLX's own server (see serve_request), and so it is kept_for_server's.
    return config.server.enabled && config.server.provider.empty() && config.server.model.empty()
        && !config.router.model.empty() && !mlx::is_model_dir(config.router.path);
}

std::string Engine::kept_for_server(const Config& config) {
    if (!config.server.enabled || serves_delegator(config)) {
        return {};
    }
    return served_file(config);
}

std::string Engine::served_id(const Config& config) {
    if (!config.server.provider.empty()) {
        return config.server.model;
    }
    const std::string file = served_file(config);
    return file.empty() ? std::string() : std::filesystem::path(file).filename().string();
}

std::string Engine::embedder_file(const Config& config) {
    return config.server.embeddings.empty()
             ? std::string()
             : resolve_model_ref(config.resolved_models_dir(), config.server.embeddings).string();
}

std::string Engine::embedder_id(const Config& config) {
    const std::string file = embedder_file(config);
    return file.empty() ? served_id(config) : std::filesystem::path(file).filename().string();
}

ModelParams Engine::file_params(const Config& config, const std::string& file, ExpertId* seat) {
    for (const Expert& expert : config.roster.experts()) {
        const ModelParams& params = config.expert(expert.id);
        if (!params.remote() && !params.path.empty() && params.path == file) {
            if (seat != nullptr) {
                *seat = expert.id;
            }
            return params;
        }
    }
    if (seat != nullptr) {
        *seat = kServerSeat;
    }
    ModelParams params = config.defaults;
    params.model = std::filesystem::path(file).filename().string();
    params.path  = file;
    params.provider.clear();
    return params;
}

ModelParams Engine::served_params(const Config& config, ExpertId* seat) {
    if (!config.server.provider.empty()) {
        if (seat != nullptr) {
            *seat = kServerSeat;
        }
        ModelParams params = config.defaults;
        params.model    = config.server.model;
        params.provider = config.server.provider;
        params.path.clear();
        return params;
    }
    ExpertId    found;
    ModelParams params = file_params(config, served_file(config), &found);
    if (found == kServerSeat) {
        params.model = config.server.model;
    }
    if (seat != nullptr) {
        *seat = found;
    }
    return params;
}

serve::Status Engine::server_status() const { return server_->status(); }

std::string Engine::new_certificate() { return server_->new_certificate(paths::https_dir()); }

void Engine::configure_server(const Config& config) {
    const std::lock_guard<std::mutex> closing(server_mutex_);
    if (!running_.load(std::memory_order_relaxed)) {
        return;   // closing, or not started: stop() and run() see to the server
    }
    serve::Settings settings;
    settings.enabled = config.server.enabled;
    settings.port    = config.server.port;
    // A provider's model is the person's credit spent with every request:
    // other computers are let at it only with a key, and without one the
    // server listens on this machine alone. Settings says so where the
    // model is chosen.
    settings.network = config.server.network && (config.server.provider.empty() || !config.server.api_key.empty());
    settings.key     = config.server.api_key;
    // HTTPS, with the person's certificate or Crucible's own, which is kept
    // with the rest of its data.
    settings.https           = config.server.https;
    settings.certificate     = paths::expand_user(config.server.certificate);
    settings.certificate_key = paths::expand_user(config.server.certificate_key);
    settings.own_dir         = paths::https_dir();
    server_->apply(settings);
}

std::string Engine::serve_blocker() const {
    if (benching()) {
        return "the benchmark";
    }
    if (is_busy()) {
        return "the chat";
    }
    return "loading";
}

serve::Answer Engine::serve_request(const serve::Ask& ask, const serve::Sink& sink) {
    // The delegator reads ahead for nobody meanwhile (see warm_delegator),
    // and goes on when this is answered.
    struct Serving {
        explicit Serving(Engine& of) : engine(of) { engine.serving_.fetch_add(1); }
        ~Serving() {
            if (engine.serving_.fetch_sub(1) == 1) {
                engine.want_warm();
            }
        }
        Serving(const Serving&)            = delete;
        Serving& operator=(const Serving&) = delete;
        Engine& engine;
    } const serving{*this};

    serve::Answer out;
    const CancelCallback cancel = [this, &sink] {
        return sink.cancel() || !running_.load(std::memory_order_relaxed);
    };
    // Nobody reads this when the client went; Crucible closing is said.
    const auto stopped = [&out] {
        out.status = 503;
        out.error  = "Crucible is closing";
        return out;
    };
    const auto pause = [] { std::this_thread::sleep_for(std::chrono::milliseconds(100)); };

    // The worker makes the host as the engine starts, and a request can come
    // before it has.
    while (!host_ready_.load(std::memory_order_acquire)) {
        if (cancel()) {
            return stopped();
        }
        pause();
    }
    // A benchmark has the cards to itself, and what it times is its model
    // alone: a request waits for it to finish.
    if (benching()) {
        sink.waiting("the benchmark");
        while (benching()) {
            if (cancel()) {
                return stopped();
            }
            pause();
        }
    }

    const Config config = this->config();
    if (ask.embed) {
        return serve_embeddings(ask, sink, config, cancel);
    }
    if (served_id(config) != ask.model) {
        out.status = 404;
        out.code   = "model_not_found";
        out.error  = "The model `" + ask.model + "` is no longer served";
        return out;
    }

    // --- a provider's model ------------------------------------------------------
    if (!config.server.provider.empty()) {
        const ModelParams params = served_params(config);
        std::string       error;
        ChatModel*        remote = hub_.model(params, error);
        if (remote == nullptr) {
            out.status = 503;
            out.error  = error.empty() ? "The provider " + params.provider + " is not set up" : error;
            return out;
        }
        return serve_with(*remote, nullptr, params, ask, sink, cancel);
    }

    // --- the delegator --------------------------------------------------------
    //
    // Under the models' lock throughout, as a route's scoring is: with it on
    // demand it is freed for an expert, and an answer halfway through it would
    // be reading memory that had gone. A route or a load waits for the
    // answer, and the answer for them. An MLX delegator scores in a helper
    // that cannot hold a conversation, so its model answers as any MLX model
    // from the folder does, below.
    if (config.server.model.empty() && !mlx::is_model_dir(config.router.path)) {
        std::unique_lock<std::mutex> host(host_mutex_, std::try_to_lock);
        if (!host.owns_lock()) {
            sink.waiting(serve_blocker());
            host.lock();
        }
        if (cancel()) {
            return stopped();
        }
        if (host_->router() == nullptr) {
            sink.waiting("loading");
            ensure_router(cancel);
            if (!is_busy()) {
                state_.set_mood(Mood::Idle);   // load_router left it saying it was loading
            }
        }
        // In a context of its own, as long as a model from the folder is
        // given where the cards hold it: routing's is a few thousand tokens,
        // and a client's conversation would push out the prompts it keeps.
        LoadedModel* model = host_->router_for_serving(config.defaults.n_ctx);
        if (model == nullptr) {
            if (cancel()) {
                return stopped();
            }
            out.status = 503;
            out.error  = "The delegator did not load";
            return out;
        }
        // Sampled as Settings, Generation says, not as it routes: greedy, and
        // sixteen tokens at most, is right for a route and wrong for an answer.
        return serve_with(*model, model, config.defaults, ask, sink, cancel);
    }

    // --- a model from the folder -------------------------------------------------
    //
    // Held under the seat that has the same file, when one does: the chat and
    // the server then share one copy, and the chat answering with it while a
    // request comes is a wait for the model, not a swap.
    ExpertId    holder;
    ModelParams params = served_params(config, &holder);
    const bool  gguf   = runner::format_of(params.path) == runner::Format::Gguf;
    if (gguf && (ask.raw || !ask.schema.empty() || (wants_template(ask) && has_pictures(ask)))) {
        params.runtime = runner::kLlama;   // the one here that can, whichever runs the rest
    }
    HeldModel held = hold_served(params, holder, sink, cancel, out);
    if (held.model == nullptr) {
        return out;
    }
    const auto          local  = [&held] { return dynamic_cast<LoadedModel*>(held.model); };
    const serve::Answer answer = serve_with(*held.model, local(), params, ask, sink, cancel);
    if (gguf && answer.refused && local() == nullptr) {
        // A runtime that reads none of this model's calls, or will not have
        // the tools once it is asked, leaves them to llama.cpp, which may.
        held           = {};
        params.runtime = runner::kLlama;
        held           = hold_served(params, holder, sink, cancel, out);
        if (held.model != nullptr) {
            return serve_with(*held.model, local(), params, ask, sink, cancel);
        }
    }
    return answer;
}

Engine::HeldModel Engine::hold_served(const ModelParams& params, const ExpertId& holder, const serve::Sink& sink,
                                      const CancelCallback& cancel, serve::Answer& out) {
    const std::string name = std::filesystem::path(params.path).filename().string();
    std::error_code   missing;
    if (!std::filesystem::exists(params.path, missing)) {
        out.status = 503;
        out.error  = name + " is not there";
        return {};
    }
    // With the delegator on demand it steps aside for a model that is not in
    // memory yet and needs its room, as it does for any expert; for one that
    // is, both are already in, and freeing it would be a load for the next
    // prompt and a saving for nobody.
    bool resident = false;
    {
        std::unique_lock<std::mutex> host(host_mutex_, std::try_to_lock);
        if (!host.owns_lock()) {
            sink.waiting(serve_blocker());
            host.lock();
        }
        const runner::Runner* runner = runner_of(params);
        if (runner != nullptr && runner->source != runner::Source::BuiltIn) {
            resident = runner_.runner() == runner && runner_.served() == params.path;
        } else {
            for (const ModelHost::Held& held : host_->held()) {
                resident = resident || held.model->path() == params.path;
            }
        }
    }
    if (cancel()) {
        out.status = 503;
        out.error  = "Crucible is closing";
        return {};
    }
    if (!resident) {
        // Said only when the delegator is to go and a route is using it: then
        // the route is waited for.
        make_room_for(params, [&sink] { sink.waiting("the chat"); });
        sink.waiting("loading");
    }
    long        load_ms = 0;
    std::string error;
    HeldModel   held = hold_model(holder, params, holder == kServerSeat ? name : expert_label(config().roster, holder),
                                  cancel, load_ms, error, [&sink] { sink.waiting("memory"); });
    if (held.model == nullptr) {
        out.status = 503;
        out.error  = cancel() || error == "stopped" ? std::string("Crucible is closing")
                                                    : name + " did not load" + (error.empty() ? std::string() : ": " + error);
        return held;
    }
    if (!is_busy() && !resident) {
        state_.set_mood(Mood::Idle);   // the load said so on the status line, and is over
    }
    // Somebody else holding it is somebody answering with it: the model takes
    // one caller at a time, and this one is next.
    if (leases_.count(params.path) > 1) {
        sink.waiting(serve_blocker());
    }
    return held;
}

serve::Answer Engine::serve_with(ChatModel& model, LoadedModel* local, ModelParams params,
                                 const serve::Ask& ask, const serve::Sink& sink,
                                 const CancelCallback& cancel) {
    serve::Answer out;
    // What the request set, over the model's own.
    if (ask.temperature)    { params.temperature    = *ask.temperature; }
    if (ask.top_p)          { params.top_p          = *ask.top_p; }
    if (ask.top_k)          { params.top_k          = *ask.top_k; }
    if (ask.min_p)          { params.min_p          = *ask.min_p; }
    if (ask.repeat_penalty) { params.repeat_penalty = *ask.repeat_penalty; }
    if (ask.max_tokens)     { params.max_tokens     = *ask.max_tokens; }
    if (ask.seed)           { params.seed           = *ask.seed; }

    const int context   = model.context_size();
    const auto too_long = [&out, context](int asked) {
        out.status = 400;
        out.code   = "context_length_exceeded";
        out.error  = crucible::detail::does_not_fit(context, asked);
        return out;
    };
    const bool      pictures  = has_pictures(ask);
    const bool      templated = wants_template(ask);
    GenerationStats stats;
    bool            answered = false;   ///< by the model's own template

    if (ask.raw) {
        // A text completion is the prompt as it is, with no template: only a
        // model on this machine can be asked one.
        if (local == nullptr) {
            out.status = 400;
            out.error  = "This model takes chat completions only";
            return out;
        }
        const int asked = local->count_tokens(ask.prompt);
        if (asked >= context) {
            return too_long(asked);
        }
        sink.waiting("");
        stats    = local->generate(ask.prompt, params, [&sink](std::string_view text) { sink.answer(text); }, cancel);
        answered = true;
    } else if (local != nullptr || (templated && ask.schema.empty() && !pictures && model.speaks_tools())) {
        // OpenAI's shape, through the model's own template: the tools and the
        // calls in it written as the model was trained to read them, and the
        // answer read back into its reasoning, its content and its calls. By
        // the runtime that has it, for a model on another.
        OpenChat chat;
        chat.messages = ask.chat;
        for (const ChatMessage& message : ask.messages) {
            chat.images.insert(chat.images.end(), message.images.begin(), message.images.end());
        }
        chat.tools               = ask.tools;
        chat.tools_text          = ask.tools_text;
        chat.tool_choice         = ask.tool_choice;
        chat.parallel_tool_calls = ask.parallel_tool_calls;
        chat.schema              = ask.schema;
        chat.effort              = ask.effort;
        chat.params              = params;
        OpenChatSink open;
        open.cancel   = cancel;
        open.on_start = [&sink] { sink.waiting(""); };
        open.on_delta = [&sink](const OpenChatDelta& delta) {
            if (!delta.reasoning.empty()) {
                sink.reasoning(delta.reasoning);
            }
            if (!delta.content.empty()) {
                sink.answer(delta.content);
            }
            if (delta.call >= 0 && sink.call) {
                sink.call(serve::CallPiece{delta.call, delta.tool.id, delta.tool.name, delta.tool.arguments});
            }
        };
        const OpenChatResult result = model.open_chat(chat, open);
        if (result.too_long > 0) {
            return too_long(result.too_long);
        }
        // A template that cannot render a conversation of plain turns -- a
        // Jinja this one cannot read, or one refusing a system message --
        // still leaves the model the chat's own way of being asked, which
        // is how every request was put to it before there were tools.
        answered = !(result.untemplated && !templated);
        if (answered && !result.error.empty()) {
            out.status  = result.refused ? 400 : 500;
            out.error   = result.error;
            out.refused = result.refused;
        }
        stats = result.stats;
    }
    if (!answered) {
        // A provider's model, one on another runtime, or one whose template
        // would not render the conversation, asked as the chat asks it: what
        // only a chat template can write is refused rather than dropped, for
        // an answer to a question it never saw is no answer.
        if (templated) {
            out.status  = 400;
            out.refused = true;
            const bool        tools  = (!ask.tools.is_null() && ask.tool_choice != "none") || has_tool_turns(ask.chat);
            const std::string format = std::string(runner::format_name(runner::format_of(params.path)));
            if (tools && !params.remote() && !pictures && ask.schema.empty()) {
                const runner::Runner* const runner = runner_of(params);
                out.error = "This model takes no tools on " + (runner != nullptr ? std::string(runner->name) : format);
            } else {
                out.error = std::string(tools ? "Tools need" : "A JSON response_format needs")
                          + " a GGUF model on this machine, and this server's is " + (params.remote() ? "a provider's" : format);
            }
            return out;
        }
        if (pictures && !model.sees_images()) {
            out.status = 400;
            out.error  = "This model reads no pictures";
            return out;
        }
        // Measured before it is sent rather than cut to fit: a model that
        // silently loses the start of a conversation, its instructions with
        // it, answers some other question. This waits for whoever is
        // answering with the model, since it reads the model's template. Of
        // one that is asked over a connection there is only an estimate here,
        // and it says itself when a prompt is too long. All but MLX, whose
        // context has no end, and which is held to the one that is set.
        const runner::Runner* const runner = params.remote() ? nullptr : runner_of(params);
        if (local != nullptr || (runner != nullptr && runner->source == runner::Source::Trainer)) {
            if (const int asked = model.prompt_tokens(ask.messages); asked >= context) {
                return too_long(asked);
            }
        }
        sink.waiting("");

        // A thinking model's working goes to the reasoning, apart from the
        // answer, as llama-server sends it: in the model's own markers when
        // it is one on this machine, on a channel of its own otherwise. The
        // answer after it from its first word, as open_chat hands one on: a
        // model puts a line or two between the two, and a client shows the
        // content as it comes.
        ResponseFilter filter;
        bool           reasoned  = false;
        bool           answering = false;
        const auto     reason    = [&sink, &reasoned](std::string_view text) {
            if (!text.empty()) {
                reasoned = true;
                sink.reasoning(text);
            }
        };
        const auto answer = [&sink, &reasoned, &answering](std::string_view text) {
            if (reasoned && !answering) {
                text.remove_prefix(std::min(text.find_first_not_of(" \t\r\n"), text.size()));
            }
            if (!text.empty()) {
                answering = true;
                sink.answer(text);
            }
        };
        const auto sort = [&](const ResponseFilter::Piece& piece) {
            reason(piece.reasoning);
            answer(piece.answer);
        };
        ChatSink chat_sink;
        chat_sink.cancel = cancel;
        if (model.reasons_inline()) {
            chat_sink.on_text = [&](std::string_view chunk) { sort(filter.feed(chunk)); };
        } else {
            chat_sink.on_text = [&](std::string_view chunk) { answer(chunk); };
        }
        chat_sink.on_reasoning = [&](std::string_view chunk) { reason(chunk); };
        // "none" is no thinking, where the model can be told so, and any
        // other level is thinking at that level: a model that does not think
        // unless asked (gpt-5.1) is told an effort only with thinking on.
        const bool             none     = ask.effort == "none";
        const std::string_view effort   = none ? std::string_view() : std::string_view(ask.effort);
        const std::string_view thinking = none ? "off" : effort.empty() ? "" : "on";
        const ChatResult result = model.chat(ChatRequest{ask.messages, params, effort, thinking}, chat_sink);
        sort(filter.flush());
        if (result.too_long > 0) {
            return too_long(result.too_long);
        }
        if (!result.error.empty()) {
            out.status = 502;
            out.error  = result.error;
        }
        stats = result.stats;
    }

    out.prompt_tokens     = stats.prompt_tokens;
    out.completion_tokens = stats.output_tokens;
    // At max_tokens, or at the end of the context, which ends a reply that
    // has more to say just the same.
    out.hit_limit = stats.hit_limit
                 || (!stats.canceled && stats.prompt_tokens + stats.output_tokens >= context - 1);
    // Cut off by Crucible closing rather than by the client or a stop
    // sequence, whose answers are whole as far as anybody asked.
    if (stats.canceled && !sink.cancel() && !running_.load(std::memory_order_relaxed)) {
        out.status = 503;
        out.error  = "Crucible is closing";
    }
    return out;
}

serve::Answer Engine::serve_embeddings(const serve::Ask& ask, const serve::Sink& sink, const Config& config,
                                       const CancelCallback& cancel) {
    serve::Answer out;
    const auto    embed_with = [&](LoadedModel& model) {
        sink.waiting("");
        Embedded made = model.embed(ask.texts, cancel);
        if (made.too_long > 0) {
            out.status = 400;
            out.code   = "context_length_exceeded";
            out.error  = made.error;
        } else if (made.error == "stopped") {
            out.status = 503;
            out.error  = "Crucible is closing";
        } else if (!made.error.empty()) {
            out.status = made.error == "An input is empty" ? 400 : 500;
            out.error  = made.error;
        }
        out.vectors       = std::move(made.vectors);
        out.prompt_tokens = made.tokens;
        return out;
    };

    // llama.cpp makes them, whatever runs the model's answers.
    const auto embed_on = [&](ModelParams params, const ExpertId& holder) {
        if (std::filesystem::is_directory(params.path)) {
            out.status = 400;
            out.error  = "Only a GGUF makes embeddings here: choose one for them in Settings, Server";
            return out;
        }
        params.runtime       = runner::kLlama;
        const HeldModel held = hold_served(params, holder, sink, cancel, out);
        auto* const     here = dynamic_cast<LoadedModel*>(held.model);
        return here == nullptr ? out : embed_with(*here);
    };

    // The model chosen for embeddings, when one is and it is the one asked.
    const std::string apart = embedder_file(config);
    if (!apart.empty() && ask.model == std::filesystem::path(apart).filename().string()) {
        ExpertId          holder;
        const ModelParams params = file_params(config, apart, &holder);
        return embed_on(params, holder);
    }
    if (ask.model != served_id(config)) {
        out.status = 404;
        out.code   = "model_not_found";
        out.error  = "The model `" + ask.model + "` is no longer served";
        return out;
    }
    if (!config.server.provider.empty()) {
        out.status = 400;
        out.error  = "A provider's model makes no embeddings here: choose a model for them in Settings, Server";
        return out;
    }
    if (config.server.model.empty() && !mlx::is_model_dir(config.router.path)) {
        // The delegator's, under the models' lock as its answers are.
        std::unique_lock<std::mutex> host(host_mutex_, std::try_to_lock);
        if (!host.owns_lock()) {
            sink.waiting(serve_blocker());
            host.lock();
        }
        if (host_->router() == nullptr) {
            sink.waiting("loading");
            ensure_router(cancel);
            if (!is_busy()) {
                state_.set_mood(Mood::Idle);
            }
        }
        LoadedModel* model = host_->router();
        if (model == nullptr) {
            out.status = 503;
            out.error  = cancel() ? "Crucible is closing" : "The delegator did not load";
            return out;
        }
        return embed_with(*model);
    }
    ExpertId          holder;
    const ModelParams params = served_params(config, &holder);
    return embed_on(params, holder);
}

}  // namespace crucible
