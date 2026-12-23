// SPDX-License-Identifier: MIT
// Crucible's on-disk configuration: which GGUF backs each expert, and how each
// one should be loaded and sampled.
#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "crucible/routing/expert.hpp"

namespace crucible {

/// How a single model is loaded onto the hardware and sampled from.
///
/// Every field has a usable default, and each expert inherits from
/// `Config::defaults` for any field its own entry leaves unset. That way the
/// common case -- nine experts that differ only by file -- stays a nine-line
/// config.
struct ModelParams {
    /// The model as written in the config: normally just a file name inside the
    /// models directory ("physics-q4.gguf"), but an absolute or ~-path is
    /// accepted so a model can live anywhere. Empty means the seat is unfilled.
    std::string model;

    /// `model` resolved to an absolute path. Derived at load time and never
    /// written back to the file.
    std::string path;

    /// The provider this model is asked through, by `Provider::id`. Empty means
    /// it is a file on this machine, which is what every seat is unless
    /// somebody decided otherwise.
    ///
    /// When it is set, `model` is the provider's own name for the model --
    /// "claude-opus-5-5", "deepseek-chat" -- rather than a file, and everything
    /// below about cards and layers does not apply: nothing is loaded, because
    /// there is nothing here to load.
    std::string provider;

    /// True when this seat is answered somewhere else. See `provider`.
    bool remote() const { return !provider.empty(); }

    // Loading
    int  n_gpu_layers = -1;        ///< -1 offloads every layer it can fit.
    int  main_gpu     = 0;
    std::string split_mode = "layer";  ///< none | layer | row | tensor
    std::vector<float> tensor_split;   ///< per-GPU share; empty = let llama.cpp decide

    /// `tensor_split` is a plan of Crucible's own (see gpu_policy.hpp), not
    /// one written in the config file. Never written to the config: it is
    /// what tells the two apart in "auto" mode, which keeps a written one.
    bool split_planned = false;

    /// Keep the weights out of host memory entirely.
    ///
    /// Derived from GpuConfig, not written to the config file: these are the
    /// llama.cpp-level knobs that the machine-wide GPU settings translate into,
    /// the same way `tensor_split` is derived from the split mode. See
    /// gpu_policy.hpp.
    bool no_host   = false;  ///< no pinned host buffer for weights
    bool vram_only = false;  ///< refuse the load rather than spill into system RAM
    bool gpu_only  = false;  ///< every layer on the GPU; no partial offload

    // Context
    int  n_ctx     = 8192;
    int  n_batch   = 512;
    int  n_threads = 0;            ///< 0 = hardware_concurrency()
    bool flash_attn = true;

    /// Keep only the attention window on a model's sliding-window layers,
    /// rather than the whole context on every layer as llama.cpp does by
    /// default. Never written to the config: ModelHost turns it on for a load
    /// the whole cache would not fit. What it costs is in
    /// LoadedModel::reuse_prefix.
    bool window_cache = false;

    /// How many sequences the context keeps apart: one, the conversation,
    /// except for the delegator, which ModelHost gives more to score labels
    /// side by side, and a model the Bench asks many questions at once.
    /// Never written to the config. See LoadedModel::score_labels and
    /// BatchChat.
    int sequences = 1;

    /// Each sequence a cache of its own, `n_ctx` divided between them,
    /// rather than the one cache the delegator's labels share with the
    /// prompt they branch from. The Bench's questions share nothing, and a
    /// shared cache is read whole for every sequence in it. Never written to
    /// the config.
    bool own_caches = false;

    /// The most context a load may take beyond `n_ctx` when the cards hold
    /// it, or 0 for `n_ctx` exactly. A turn with the tools asks for more: it
    /// reads whole files and thinks before every action, and a reply with no
    /// cap stops where the context ends. Never written to the config. See
    /// ModelHost::with_room.
    int n_ctx_most = 0;

    /// On the processor alone, whatever cards there are: no layer, cache or
    /// compute buffer on any of them. Never written to the config: ModelHost
    /// sets it for a delegator the cards have no room for beside the experts
    /// in use. See ModelHost::acquire_router.
    bool on_processor = false;

    // Sampling
    float temperature   = 0.7F;
    float top_p         = 0.95F;
    int   top_k         = 40;
    float min_p         = 0.05F;
    float repeat_penalty = 1.05F;
    int   repeat_last_n  = 64;
    int   max_tokens     = 2048;   ///< hard cap per reply; -1 = until EOG
    std::uint32_t seed   = 0xFFFFFFFFU;  ///< 0xFFFFFFFF = random each run

    // Reasoning
    //
    // How hard this seat's model thinks, and whether it thinks at all, when
    // it is asked through the box. Empty for either is "as the box says"
    // (Config::reasoning_effort and Config::thinking). A seat's own because
    // no two models take the same levels: GPT OSS at high and Claude at max
    // are both the most each takes. See llm/reasoning.hpp. Written only for
    // an expert, and only when set.
    std::string effort;     ///< a word on reasoning::scale(), or empty
    std::string thinking;   ///< "on", "off", or empty

    /// The runtime this seat's model runs on, by its id in runner/catalog.hpp:
    /// "smallm". Empty is the one chosen for the model's format
    /// (Config::runtimes), and without that the usual one: llama.cpp for a
    /// GGUF. Written only for an expert, and only when set.
    std::string runtime;

    /// Fill any field this entry left at its default from `base`.
    /// The model is never inherited -- an expert without its own file is unfilled.
    void inherit_from(const ModelParams& base);
};

/// Somewhere a model can be asked that is not this machine.
///
/// Crucible is local first and stays that way: nothing here exists until a
/// provider is added by hand, and a prompt only leaves the machine when it is
/// routed to a seat that names one. What this is for is the expert you cannot
/// run -- a frontier model as the specialist of last resort, or as the default
/// expert that catches what the local ones could not place.
///
/// Two wire formats cover everything worth talking to. `anthropic` is Claude's
/// own Messages API. `openai` is the chat-completions shape that OpenAI
/// defined and everybody else adopted: OpenAI, Gemini, DeepSeek, Moonshot's
/// Kimi, Cloudflare Workers AI, OpenRouter, Groq -- and a llama.cpp, Ollama or
/// LM Studio server on another machine on your own network.
struct Provider {
    /// A short name the config refers to it by, unique among providers.
    std::string id;

    /// What it is called on screen. Falls back to `id`.
    std::string name;

    /// "anthropic" or "openai". See above.
    std::string kind = "openai";

    /// Where its API is. Empty means the kind's own default, which only
    /// `anthropic` and plain OpenAI have: every other service is an `openai`
    /// provider with its own address.
    std::string base_url;

    /// The key, as typed -- or "env:NAME" to read it from an environment
    /// variable instead, which keeps it out of the config file altogether.
    /// Left empty, the conventional variable for the service is tried
    /// (ANTHROPIC_API_KEY, OPENAI_API_KEY and so on).
    ///
    /// Written to config.json in plain text when it is typed here. Anyone who
    /// can read the config can read the key, and the settings screen says so.
    std::string api_key;

    /// The models it is known to offer, as last listed. A convenience for the
    /// picker, not a restriction: a seat may name a model this does not list.
    std::vector<std::string> models;

    const std::string& label() const { return name.empty() ? id : name; }

    /// `base_url`, or the kind's default when it is empty. No trailing slash.
    std::string endpoint() const;

    /// The key to send: `api_key` itself, the variable it points at, or the
    /// service's conventional variable. Empty when there is none anywhere --
    /// which is right for a server on your own network that wants no key.
    std::string resolved_key() const;

    /// The environment variable `resolved_key` falls back to, or empty when
    /// this service has no convention. Shown on the settings screen so "leave
    /// it blank" is an instruction somebody can follow.
    std::string conventional_key_variable() const;

    /// True when the address is this machine or a private network: localhost,
    /// a 10.x or 192.168.x address, a `.local` name.
    ///
    /// Two things turn on it. A prompt sent to one of these has not left your
    /// network, so the screen does not say that it has; and plain `http://`
    /// to one of these is ordinary, where to anywhere else it would put the
    /// key on the wire for anyone in between to read.
    bool on_your_network() const;
};

/// The slug for a provider name: lower case, dashes, nothing else.
std::string provider_id_from_name(std::string_view name);

/// Which API shape a provider at `base_url` speaks, from the address alone:
/// "anthropic" for Anthropic's own host, "openai" for everything else -- which
/// is what everything else speaks. An empty address is Anthropic's default
/// only when nothing says otherwise, so it reads as "openai" here; the caller
/// that means Anthropic says so.
std::string provider_kind_for(std::string_view base_url);

/// A service worth having a button for.
///
/// One table, used three ways: the settings screen offers each as a starting
/// point, a provider's address is matched against it to find the environment
/// variable its key conventionally lives in, and the README's list of what
/// can be reached is this list.
///
/// Deliberately no model names. A list of those is out of date the week it
/// is written; the provider is asked instead, and a model can always be
/// named by hand.
struct KnownService {
    std::string_view name;          ///< "DeepSeek"
    std::string_view kind;          ///< "anthropic" or "openai"
    std::string_view base_url;      ///< empty for the kind's default
    std::string_view host_part;     ///< what its address contains: "deepseek.com"
    std::string_view key_variable;  ///< "DEEPSEEK_API_KEY", or empty when it wants none
    std::string_view note;          ///< one line for the settings screen, or empty
};

const std::vector<KnownService>& known_services();

/// How the delegator's answer is acted on.
struct RoutingConfig {
    /// Below this confidence the delegator is treated as undecided and the
    /// prompt goes to `default_expert` instead -- or is taken at face value
    /// when there is none. 0 disables the check entirely.
    float min_confidence = 0.60F;

    /// The expert that catches what does not fit: a prompt the delegator could
    /// not place confidently, or one routed to a seat with no model.
    ///
    /// An ordinary seat, named by id, and empty by default. Crucible used to
    /// ship a tenth built-in expert called Fallback for this; with a roster the
    /// user owns, a general-purpose expert is something they add and name
    /// themselves, and this says which one it is. Empty means there is none, and
    /// an uncertain route is taken at face value rather than being sent nowhere.
    ExpertId default_expert;

    /// Keep the delegator in memory whatever an expert needs.
    ///
    /// Off by default, which is the setting that makes the whole design work on
    /// one machine. The delegator and the experts stay loaded while the cards
    /// hold them side by side; an expert that needs the delegator's room gets
    /// it, and the delegator comes back after the answer, beside the expert
    /// when they fit and on the processor when they do not and the GPU
    /// settings allow it (see ModelHost::acquire_router). The peak is the
    /// larger of the two rather than their sum, which is what makes room for a
    /// delegator big enough to route well *and* an expert as large as the
    /// cards will hold, and a follow-up question to the same expert loads
    /// nothing.
    ///
    /// On, it is loaded once and stays on the cards -- and its whole footprint
    /// is gone from every expert that follows for the rest of the session.
    /// That is a good trade only when the delegator is small next to the card,
    /// which is why it is a choice and not the default: the honest default is
    /// the one that does not quietly cost an expert the memory it needed.
    ///
    /// Off once meant a load of each model for every prompt: the delegator
    /// freed before every expert and every expert freed after its answer. On
    /// cards wired for one lane that was half a minute and more per prompt.
    ///
    /// Either way, an expert chosen in the box sends the delegator away until
    /// the box is set back to it: nothing is routed meanwhile, and the
    /// person who chose that expert wants its memory for it (Engine::choose).
    bool keep_delegator_loaded = false;
};

/// How the machine's GPUs are used.
///
/// This is a property of the hardware rather than of any one model, so it is
/// configured once and applied to every model that gets loaded. Per-model
/// `tensor_split` values in the config file are only honored while `mode` is
/// "auto" -- otherwise this wins, and the settings screen is the one place the
/// arrangement is decided.
struct GpuConfig {
    /// auto | even | priority | single. See runtime/devices.hpp for what each
    /// one does; "auto" leaves the decision to llama.cpp.
    std::string mode = "auto";

    /// Device indices, best first. Only read in "priority" mode. Indices are
    /// ggml's, which is what `/devices` prints.
    std::vector<int> priority;

    /// The device "single" mode puts everything on, and the one llama.cpp uses
    /// for small tensors in the other modes.
    int main_gpu = 0;

    /// Put every layer on the GPU, whatever "GPU layers" says.
    ///
    /// llama.cpp will happily run part of a model on the processor -- that is
    /// what a GPU-layer count lower than the model's layer count means -- and
    /// the CPU's share is slower than the GPU's by two orders of magnitude, so
    /// a model that is 90% offloaded runs at roughly the speed of one that is
    /// not offloaded at all. Nobody chooses that on purpose; they get there by
    /// leaving a number behind in the config.
    ///
    /// On, this pins the offload to every layer plus the output whenever there
    /// is a GPU to put them on, and stops the weights being staged through
    /// host memory. It does nothing on a machine with no GPU, where the
    /// processor is the only thing there is to compute on.
    bool gpu_only = true;

    /// Refuse to load a model that does not fit in dedicated video memory.
    ///
    /// A graphics driver asked for more memory than the card has does not
    /// usually fail. It spills the excess into system RAM and carries on, and
    /// the model then runs perhaps twenty times slower with nothing on screen
    /// to say why -- which is a far worse outcome than being told it will not
    /// fit. On, Crucible checks the free video memory first and says so. How
    /// the file is read is a separate question (see reading_for): a copy in
    /// the operating system's file cache is memory it gives back on demand,
    /// and what makes a model come back in under a second rather than from
    /// the disk.
    bool vram_only = false;
};

/// What the experts can reach beyond the machine.
///
/// Everything here is off by default. Crucible is local-first, and a program that
/// quietly started sending what you typed to a search engine would not be.
/// A Model Context Protocol server: a program that offers tools to every
/// expert. See tools/mcp.hpp.
struct McpServer {
    std::string                        name;      ///< "github"
    std::string                        command;   ///< "npx"
    std::vector<std::string>           args;      ///< "-y", "@modelcontextprotocol/server-github"
    std::map<std::string, std::string> env;       ///< keys a server wants: GITHUB_TOKEN
    bool                               enabled = true;
};

struct ToolsConfig {
    /// Let experts look things up. See tools/web_search.hpp.
    bool web_search = false;

    /// duckduckgo | wikipedia | searxng | brave
    std::string search_provider = "duckduckgo";

    /// The address of your own searxng instance, for that provider.
    std::string search_endpoint;

    /// The API key for brave. Written to the config file in plain text, which
    /// is worth knowing before putting one there.
    std::string search_api_key;

    int search_results = 5;   ///< how many to hand the expert
    int search_timeout = 10;  ///< seconds before giving up

    /// How many times one prompt may search before it has to answer. A model
    /// that searches, reads the results and wants to search again is being
    /// useful; one that does it eight times is stuck.
    int search_rounds = 2;

    /// How many actions one prompt may take: reading a file, changing it and
    /// running the tests is three. A prompt is worked until what was asked is
    /// done, so this is the backstop for one that never gets there, not a
    /// budget it is expected to spend.
    int actions = 60;

    /// Apply a file edit without asking first.
    ///
    /// Off, every WRITE an expert makes in Chat stops and shows you the file as
    /// it is beside the file as it would be, and nothing is written until you
    /// pick one. On, the edit lands and you read about it afterwards.
    ///
    /// Off by default, because the two are not the same risk. Trusting a folder
    /// says Crucible may work in it; it does not say every change an expert
    /// proposes is one you wanted, and a model that rewrites the wrong file is
    /// not a rare event -- it is a Tuesday. The toggle is in the chat bar rather
    /// than buried here, because whether you are watching is a decision that
    /// changes between one prompt and the next.
    bool auto_edits = false;

    /// What to do when the conversation outgrows the context. See Overflow.
    ///
    /// Stored as a word rather than the enum so a config file stays readable
    /// and an unknown value degrades to the default instead of to whatever
    /// integer happened to be written.
    std::string overflow = "rolling";

    /// Seconds a single command may take before it is killed. A build of a
    /// project is minutes; a command still going after this is stuck, and a
    /// prompt waiting on it has stopped working.
    ///
    /// The last of what used to be three switches here. Reading, writing and
    /// running in the project directory were each a setting of their own, on
    /// top of the folder trust Crucible already asks for -- so a person who had
    /// said yes to the trust question still found that nothing could be edited,
    /// with no indication of which of two boxes they had not ticked. Trust is
    /// the decision now, asked once per folder and asked in the terms it is
    /// actually about. See tools/workshop.hpp.
    int workshop_timeout = 120;

    /// Let experts see and work the screen: take screenshots, move and click
    /// the mouse, type, press keys, scroll. See tools/computer.hpp.
    ///
    /// Off by default, and the one switch here that is worth reading twice.
    /// Trusting a folder lets an expert change what is in it; this lets one
    /// act as you, on everything on the screen, with no folder around it. A
    /// model that mis-reads a screenshot will click on the wrong thing, and
    /// the wrong thing can be anything. Where a platform asks for a
    /// permission first -- macOS asks for Accessibility and Screen Recording
    /// -- the first attempt says so.
    bool computer_control = false;

    /// MCP servers whose tools every expert is offered, through TOOL.
    std::vector<McpServer> mcp;
};

/// What to do when a conversation no longer fits in the context.
///
/// Every long conversation reaches this eventually: the context is a fixed
/// number of tokens and a transcript is not. The three answers are the three
/// anybody has ever wanted, and which is right depends on what the conversation
/// is -- so it is a setting rather than a decision made once in the engine.
enum class Overflow {
    /// Drop the oldest exchanges until it fits, one at a time.
    ///
    /// The default, and right for a conversation: what was said an hour ago
    /// matters less than what was said a minute ago, and the model keeps its
    /// grip on the thread it is actually on.
    RollingWindow,
    /// Keep the beginning and the end, drop the middle.
    ///
    /// For a conversation that opened with something that has to survive -- a
    /// specification, a file, a set of rules -- and has since wandered. A
    /// rolling window throws exactly that away first.
    TruncateMiddle,
    /// Refuse rather than forget.
    ///
    /// Nothing is dropped and the turn does not run. For work where a silently
    /// shortened context would be worse than no answer: the model cannot tell
    /// you what it stopped being able to see, so this makes the program say it
    /// instead.
    StopAtLimit,
};

std::string_view overflow_id(Overflow policy);
Overflow         overflow_from_id(std::string_view id);

/// How the window behaves, as opposed to how the models do.
struct UiConfig {
    /// Ask GitHub, once a day, whether there is a newer Crucible.
    ///
    /// On by default, and it is the one thing in this program that reaches the
    /// network without being asked to. What it sends is a request for a public
    /// version number -- nothing about the machine, the models, the config or
    /// anything typed -- and what it does with the answer is show a word in the
    /// corner. Crucible is installed by compiling, so without this a copy has
    /// no way of learning that the crash it hits every morning was fixed a
    /// month ago. See app/update.hpp.
    bool check_updates = true;

    /// Offer pre-releases and betas too: the check, and Update now, take the
    /// newest of everything published rather than the newest release. Off
    /// unless somebody asks for what is not finished.
    bool prereleases = false;

    /// Keep the runtimes up to date, as LM Studio does: once a day, a newer
    /// llama.cpp published for this Crucible is fetched, with its backends,
    /// and the next start runs on it. Nothing of the program changes. See
    /// runtime/llama_versions.hpp.
    bool runtime_updates = true;

    /// Where Crucible's own source is, when it is not where the running
    /// program was built from: a checkout somebody pointed it at, so that
    /// Crucible can be built on like any other project. See self_source.hpp.
    std::string source_dir;

    /// The family the interface is drawn in, by name: anything installed on
    /// the machine. Empty means the system's own font. Code stays in the
    /// system's monospace unless the chosen family is one; see ui/base.js.
    std::string font;
};

/// The API server: one model on this machine, offered to other programs at
/// an address in OpenAI's shape, the way LM Studio and llama-server offer
/// one. See serve/server.hpp.
///
/// Off until somebody turns it on. Until then Crucible listens on no port at
/// all, and when it does, it is on this machine alone unless `network` says
/// otherwise.
struct ServerConfig {
    /// The port nobody else's local server sits on by default: LM Studio has
    /// 1234, llama-server 8080, Ollama 11434. So Crucible's can run beside
    /// any of them without either being moved.
    static constexpr int kDefaultPort = 8338;

    bool enabled = false;

    /// What it serves: a model as a seat names one, a file in the models
    /// folder or a path, or empty for the delegator.
    std::string model;

    /// The provider `model` is asked through, by Provider::id, or empty for
    /// a model on this machine. Every request to one is spent from the
    /// person's credit, so it is served to other computers only with a key
    /// set: without one the server listens on this machine alone.
    std::string provider;

    /// What /v1/embeddings answers with when a request names no model: a
    /// model as a seat names one -- an embedding model, as a rule -- or empty
    /// for the model served.
    std::string embeddings;

    int port = kDefaultPort;

    /// Every address this machine has rather than 127.0.0.1 alone: LM
    /// Studio's "Serve on Local Network".
    bool network = false;

    /// What a request must carry as `Authorization: Bearer <key>`. Empty
    /// leaves the server open to whoever can reach it. Written to config.json
    /// in plain text, like a provider's key.
    std::string api_key;

    /// HTTPS rather than HTTP. With the certificate file named here, PEM or
    /// DER, and its key in `certificate_key`, or after the certificate in
    /// its file when that is empty. With none named, a certificate Crucible
    /// makes for this machine once and keeps (paths::https_dir).
    bool        https = false;
    std::string certificate;
    std::string certificate_key;
};

/// The whole config file.
struct Config {
    /// Where the GGUFs live. Empty means the built-in default,
    /// ~/.local/share/crucible/models. May be moved anywhere on the system.
    std::string models_dir;

    ModelParams router;    ///< the always-resident delegator
    ModelParams defaults;  ///< inherited by every expert

    /// Who the experts are. Crucible ships none: every seat is one somebody
    /// added, and it is part of the config because it has to survive a
    /// restart -- it is the user's list, not the program's.
    ///
    /// Defaulted rather than left empty so that every path which builds a
    /// Config without reading a file -- the tests, the parse-failure fallback,
    /// a first run -- gets a working expert list rather than a program with
    /// nowhere to route to.
    Roster roster = Roster::bare();

    /// Which GGUF backs each seat, keyed by `Expert::id`.
    ///
    /// A map rather than an array parallel to the roster: the two are edited
    /// independently -- ejecting an expert must not renumber the model
    /// assignments of the seats after it -- and a key that no longer names a
    /// seat is simply an entry nothing reads, which is the right outcome for a
    /// config file someone hand-edited.
    std::map<ExpertId, ModelParams> experts;

    /// Providers that have been added. Empty on every install until somebody
    /// adds one: see Provider.
    std::vector<Provider> providers;

    /// The runtime each format of model runs on, by the format's id: "smallm"
    /// for "gguf". For every seat without one of its own
    /// (ModelParams::runtime). A format that is not here runs on its usual
    /// one: llama.cpp, or whichever that reads it is installed.
    std::map<std::string, std::string> runtimes;

    RoutingConfig routing;
    GpuConfig     gpu;
    ToolsConfig   tools;
    UiConfig      ui;
    ServerConfig  server;

    /// How hard a reasoning model should think: a word on reasoning::scale()
    /// (minimal, low, medium, high, xhigh, max), or empty for each model's
    /// own default. The box's setting, for every seat without one of its own
    /// (ModelParams::effort), and turned into the nearest level each model
    /// takes (reasoning::nearest).
    ///
    /// A model on this machine is told it through its chat template, which
    /// takes it as `reasoning_effort` and writes it where the model reads it.
    /// A provider's is sent it as a field of the request. Measured on
    /// gpt-oss-20b: high produces more working than low on every prompt that
    /// produced any.
    ///
    /// "none" in a file is read as `thinking` off and this left empty, which
    /// is what it meant to 1.6.0.
    std::string reasoning_effort = "medium";

    /// Whether a model that can think or not should: "on", "off", or empty
    /// for its own default. The box's setting, for every seat without one of
    /// its own (ModelParams::thinking). A model that cannot be switched is
    /// never asked.
    std::string thinking;

    std::string system_prompt =
        "You are Crucible, a focused local expert. Answer precisely and completely, "
        "showing your reasoning when it helps. Prefer concrete detail over hedging.";

    /// The parameters for one seat, with `defaults` already inherited. Returns
    /// an unfilled entry for a seat with nothing assigned.
    const ModelParams& expert(const ExpertId& id) const;

    /// True when this seat has a model behind it: a GGUF, or a provider's.
    bool has_expert(const ExpertId& id) const;

    /// The provider with this id, or null. Null for an empty id, which is the
    /// answer for every local seat.
    const Provider* provider(std::string_view id) const;

    /// Seats that currently have a model file configured, in roster order.
    std::vector<ExpertId> configured_experts() const;

    /// True when no expert and no router model is configured at all -- the
    /// state a first run lands in, which the UI explains rather than crashing on.
    bool is_empty() const;

    /// The models directory as an absolute path, applying the default when the
    /// config leaves it blank.
    std::filesystem::path resolved_models_dir() const;

    /// Re-resolve every model reference against the models directory. Call
    /// after changing `models_dir` or any model assignment.
    void resolve_models();
};

/// Load the config, creating a documented default file if none exists.
/// `warnings` collects non-fatal problems (a bad enum, a missing model file)
/// so the UI can surface them instead of failing the whole startup.
Config load_config(const std::filesystem::path& file, std::vector<std::string>& warnings);

/// Convenience overload using `paths::config_file()`.
Config load_config(std::vector<std::string>& warnings);

/// Write a fully-populated config with every field spelled out, so the file
/// doubles as the reference for what is tunable.
void write_default_config(const std::filesystem::path& file);

/// Serialize `config` back to disk. This is what the in-app settings editor
/// calls, so it must round-trip everything the loader understands.
/// Returns false if the file could not be written.
/// The configuration as JSON text, exactly as save_config would write it.
///
/// For the API, so an interface and the config file cannot disagree about the
/// shape. Returned as a string rather than an nlohmann value to keep that
/// header out of this one, which half the program includes.
std::string config_to_json_text(const Config& config);

/// Read a configuration back out of JSON text, as `config_to_json_text`
/// writes it. Anything the document leaves out keeps its default, so a patch
/// merged over the current document is a complete configuration.
///
/// `warnings` collects the same complaints loading a file would produce. An
/// unparseable document yields the built-in defaults rather than throwing.
Config config_from_json_text(std::string_view text, std::vector<std::string>& warnings);

bool save_config(const Config& config, const std::filesystem::path& file);

/// Convenience overload using `paths::config_file()`.
bool save_config(const Config& config);

/// `mine` with whatever another Crucible saved to the file meanwhile.
///
/// The app and cruciblecli share one config file, and each holds it in memory
/// and writes it whole. `base` is what this one last knew the file to hold,
/// `mine` that with its own changes, and `saved` the file as it is now. What
/// only one side changed is kept, down to a single field of a single expert,
/// and where both changed the same value this side's stands, as the newer.
/// Nothing, when the file has nothing new in it or could not be read.
std::optional<Config> merge_saved_config(const Config& base, const Config& mine, std::string_view saved);

}  // namespace crucible
