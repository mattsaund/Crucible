// SPDX-License-Identifier: MIT
//
// The runtimes there are to choose from.
//
// llama.cpp is in the program, and is what a model runs on unless somebody
// chooses otherwise. Each of the others is a program of its own that serves
// one model over HTTP in OpenAI's shape: SmaLLM, KoboldCpp, vLLM and the rest.
// Crucible fetches the one asked for from whoever makes it, keeps it in a
// folder of its own, starts it on this machine for one model at a time, and
// asks it the way it asks a provider. So one more of them is a row here, and
// each has its own version, updated without a new Crucible and without the
// others.
//
// A row says what a runtime reads, which machines it runs on, where its
// versions come from and how it is started. Every command here was run
// against a real model before it was written down.
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "crucible/runner/cards.hpp"
#include "crucible/runner/format.hpp"
#include "crucible/runner/machine.hpp"

namespace crucible::runner {

/// Where a runtime's versions come from.
enum class Source {
    BuiltIn,   ///< llama.cpp, in the program: see runtime/llama_versions.hpp
    Trainer,   ///< MLX on a Mac, in the training environment: lab/mlx_runtime.hpp
    Release,   ///< files on its GitHub releases
    Packages,  ///< Python packages, in an environment of their own
};

/// One model to be served, and what there is to serve it with.
struct Launch {
    std::filesystem::path folder;    ///< the runtime's installed version
    std::filesystem::path program;   ///< what to run: its program, or its environment's Python
    std::filesystem::path model;
    Format                format = Format::None;
    int                   port    = 0;
    int                   context = 8192;
    std::vector<Card>     cards;     ///< the ones to use. None: the processor
    std::filesystem::path work;      ///< an empty folder for whatever it needs to be given in a file
    bool                  tools = true;   ///< whether it is told how to read the model's calls: see Command
};

/// How to start one.
struct Command {
    std::vector<std::string> argv;
    std::vector<std::string> env;

    std::string model = "default_model";   ///< what a request calls the model
    std::string ready = "/v1/models";      ///< answers 200 once the server listens

    /// It reads the calls this model makes to the tools it is offered, and
    /// hands them back apart from its words. Whether the model can make any
    /// is for its template to say.
    bool tools = true;

    /// With tools on offer it hands a reply of this model's on only once it is
    /// whole: nothing on screen for as long as that takes. An expert is told
    /// the lines to write instead.
    bool lines = false;

    /// What is left to do once it listens and before it is asked anything:
    /// Ollama is told of the model then. Empty for nothing.
    std::function<bool(const std::string& base, const std::function<bool()>& cancel, std::string& error)> once_up;
};

/// The Python packages a runtime is.
struct Packages {
    std::string              main;     ///< the one its version is the version of
    std::string              extra;    ///< what of its optional parts goes in with it: "serving"
    std::string              python;   ///< the Python they are for: "3.12"
    std::vector<std::string> with;     ///< what goes in beside it
    /// PyTorch's build for this machine's driver, rather than the one PyPI
    /// has, which on Windows is for the processor alone.
    bool                     torch_for_driver = false;
    /// A repository whose code is the runtime, with what it needs listed in
    /// its pyproject.toml, `main` among them under `extra`: the version
    /// pinned there is the runtime's.
    std::string              app;
};

struct Runner {
    std::string_view id;
    std::string_view name;
    std::string_view about;   ///< what it is good for, in a few words
    std::string_view page;    ///< where it lives
    std::string_view terms;   ///< its license, as SPDX writes it

    std::vector<Format> reads;
    Source              source = Source::Release;

    /// Empty when it runs on `machine`; what it needs otherwise.
    std::string (*needs)(const Machine& machine) = nullptr;

    // --- Source::Release ---
    std::string_view repository;   ///< "mattsaund/SmaLLM"
    /// A file on its newest release that names the release with the files on:
    /// llama.cpp's stable releases each point to one of its builds.
    std::string_view points_to;
    /// The files of a release to fetch for `machine`, by name out of
    /// `names`. Empty when it has none for it.
    std::vector<std::string> (*pick)(const Machine& machine, const std::vector<std::string>& names) = nullptr;
    /// The program among them, without ".exe".
    std::string_view program;
    /// Left to do with the files once they are out: `folder` holds them.
    bool (*settle)(const std::filesystem::path& folder, const std::function<bool()>& cancel, std::string& error) = nullptr;

    // --- Source::Packages ---
    Packages (*packages)(const Machine& machine) = nullptr;

    /// About what a first install downloads, for one whose files do not say.
    std::uint64_t download = 0;

    /// How it is started for a model. False with `error` when it cannot be.
    bool (*command)(const Launch& launch, Command& out, std::string& error) = nullptr;

    /// It can divide a model between cards, and run what does not fit on the
    /// processor. One that cannot needs the whole model on one card.
    bool divides = false;
    /// It runs on a graphics card and on nothing else.
    bool card_only = false;
    /// Whether it can use `card` on `machine`. Null for one that uses any.
    bool (*uses)(const Machine& machine, const Card& card) = nullptr;
    /// Says a limit even for "until it stops", because its own is short.
    bool wants_limit = false;
    /// It refuses a request with a sampling setting OpenAI does not have:
    /// top_k, min_p.
    bool plain_sampling = false;
    /// Thinking is switched off by an effort of "none", not through the
    /// model's template.
    bool off_is_none = false;
    /// Where its server says how long the prompt of a request is, for one
    /// that would drop the start of the prompt to make room for the longest
    /// reply allowed, and not say so.
    std::string_view counts;
    /// It draws the same lots every time, and writes the same reply to the
    /// same prompt, unless each request says where to start.
    bool same_lots = false;
    /// It compiles for the card the first time it runs, a minute or two of
    /// it, and keeps what it made.
    bool slow_first = false;

    /// The ways of rounding weights off it cannot read, as a config.json
    /// calls them. It says so when it is asked to, or loads the model and
    /// answers in nonsense, so it is not asked.
    std::vector<std::string_view> refuses;

    bool reads_format(Format format) const;
    bool takes(std::string_view method) const;   ///< see quant_method; every one takes none at all
};

/// llama.cpp's id: the one that is always here, and the only one that makes
/// embeddings and answers the API server's schemas.
inline constexpr const char* kLlama = "llama.cpp";

/// Every runtime, llama.cpp first, in the order they are listed.
const std::vector<Runner>& catalog();

/// The one with `id`, or null.
const Runner* find(std::string_view id);

/// Whether any of them reads `format`: a model nothing here can run is not
/// listed among the models.
bool any_reads(Format format);

/// Those of `cards` that `runner` can use, in the same order.
std::vector<Card> usable(const Runner& runner, std::vector<Card> cards, const Machine& machine = machine_here());

/// Where `runner` runs a model on `machine`, when that may surprise somebody:
/// "on the processor here" when it leaves the graphics card alone, "on the
/// GeForce RTX 4070 here" when it leaves another one alone. Empty when it uses
/// what there is.
std::string surprise_here(const Runner& runner, const Machine& machine = machine_here());

/// uv, which installs the Python ones: fetched like a runtime, never listed.
const Runner& uv();

namespace detail {

/// A model's memory for each token of context, by its folder's config.json:
/// two vectors a layer for every head it keeps apart. 0 when it does not say.
std::uint64_t context_bytes_per_token(const std::filesystem::path& folder);

/// The share of a card's memory a runtime that takes a share is to be given:
/// the weights, the context, and room to work in, and never more than is
/// free. Between 0.05 and 0.92.
double share_of_card(const Launch& launch);

/// The same for one that wants the share of what is free once the weights are
/// in, for the context alone.
double share_of_rest(const Launch& launch);

/// The numbers `smallm devices` gives `cards`, "2" or "1,2", out of what it
/// printed. Empty when one of them is not in it.
std::string smallm_devices(const std::string& printed, const std::vector<Card>& cards);

/// What each of the three that want to be told calls the way a model writes a
/// call to a tool, by its chat template: "hermes", "qwen3" and "qwen" for a
/// Qwen 3. Empty is one it has no reader for. SGLang works most out itself.
struct CallReader {
    std::string_view vllm;
    std::string_view lmdeploy;
    std::string_view sglang = "auto";
};
CallReader call_reader(std::string_view chat_template);

/// Whether an expert is told the lines on KoboldCpp, see Command. It hands a
/// reply on as it comes where it knows the mark this model's calls start with.
bool lines_on_koboldcpp(std::string_view chat_template);

/// Whether `error` is of a version that has no reader by the name it was told.
bool knows_no_reader(std::string_view error);

}  // namespace detail

}  // namespace crucible::runner
