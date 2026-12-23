// SPDX-License-Identifier: MIT
//
// Owning llama.cpp.
//
// Two responsibilities that must not be separated: redirecting llama.cpp's
// logging away from stderr (nobody is reading it there), and enforcing
// the rule that makes Crucible's memory budget work -- an expert nobody is
// using stays only until a load needs its room, the least recently used going
// first, and one somebody is using stays, with the next loaded beside it only
// when there is room. See engine/leases.hpp.
//
// One call at a time: the engine holds a lock around every one, whichever of
// its threads makes it, and none of them is the UI's, so the window never
// blocks behind a model load.
#include "crucible/llm/model_host.hpp"

#include "crucible/util/text.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <numeric>
#include <optional>
#include <random>
#include <regex>
#include <set>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <ggml-backend.h>
#include <llama.h>
// llama.cpp's staging header, for llama_get_memory_breakdown: the one place it
// says what a load would put on each card. Its own words are "breaking changes
// are allowed", which costs little here: the llama.cpp tag is pinned, so a
// change shows up as a compile error at the upgrade that brings it.
#include <llama-ext.h>

#if defined(CRUCIBLE_HAS_MTMD)
#include <mtmd.h>
#endif

#if defined(__linux__) || defined(__APPLE__)
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "crucible/config/gpu_policy.hpp"
#include "crucible/llm/decode.hpp"
#include "crucible/llm/model_catalog.hpp"
#include "crucible/llm/model_shape.hpp"
#include "crucible/llm/sampling.hpp"
#include "crucible/llm/weights.hpp"
#include "crucible/runtime/devices.hpp"
#include "crucible/runtime/registry.hpp"
#include "crucible/runtime/trial.hpp"
#include "crucible/util/format.hpp"
#include "crucible/util/log.hpp"
#include "crucible/util/platform.hpp"
#include "crucible/util/resources.hpp"

namespace crucible {
namespace {


// --- llama.cpp logging -----------------------------------------------------
// llama.cpp writes progress and diagnostics to stderr by default. In a
// windowed program that goes nowhere anybody will look, so everything is diverted
// to Crucible's log (util/log.hpp). The callback is global and can fire from
// llama.cpp's own threads.

void log_to_file(ggml_log_level level, const char* text, void* /*user_data*/) {
    if (text == nullptr) {
        return;
    }
    // A few, because the useful one -- "unknown model architecture" -- is
    // followed by one that only says the load failed.
    if (std::vector<std::string>& errors = reported_errors();
        level == GGML_LOG_LEVEL_ERROR && errors.size() < 8) {
        errors.emplace_back(text);
    }
    // Not llama.cpp's debug lines: one per tensor, thousands a load, each one
    // a write to the disk while the model waits, in a log nobody can read for
    // them. The rest of a line that was one of those goes with it.
    thread_local bool skipping = false;
    if (level == GGML_LOG_LEVEL_DEBUG) {
        skipping = true;
        return;
    }
    if (level == GGML_LOG_LEVEL_CONT && skipping) {
        return;
    }
    skipping = false;
    const char* tag = "info ";
    switch (level) {
        case GGML_LOG_LEVEL_ERROR: tag = "error"; break;
        case GGML_LOG_LEVEL_WARN:  tag = "warn "; break;
        case GGML_LOG_LEVEL_DEBUG: tag = "debug"; break;
        default: break;
    }
    log::piece(tag, text);
}

/// Why a load failed, in llama.cpp's words: its "error loading model" line
/// when it wrote one, else its first error. Empty when it said nothing.
std::string load_failure() {
    const std::vector<std::string>& errors = reported_errors();
    std::string reason;
    for (const std::string& line : errors) {
        const std::size_t at = line.find("error loading model: ");
        if (at != std::string::npos) {
            reason = line.substr(at + 21);
            break;
        }
    }
    if (reason.empty() && !errors.empty()) {
        reason = errors.front();
        if (const std::size_t colon = reason.find(": "); colon != std::string::npos && colon < 48) {
            reason.erase(0, colon + 2);   // the function that said it
        }
    }
    while (!reason.empty() && (reason.back() == '\n' || reason.back() == ' ')) {
        reason.pop_back();
    }
    return reason;
}

/// Bridges llama.cpp's C progress callback to the std::functions the caller
/// gave us: one to report how far along the load is, one to ask whether it
/// should still be happening.
///
/// Returning false from the C callback aborts the load, which is the only way
/// out of one. That mattered more than it looked: a thirty-gigabyte expert is
/// the better part of a minute off the disk, and until this was wired up the
/// answer to "stop" during that minute was that nothing happened -- no token,
/// no error, no way back -- which is indistinguishable from a program that has
/// hung, because for that minute it had.
struct ProgressBridge {
    const ProgressCallback* progress  = nullptr;
    const CancelCallback*   cancel    = nullptr;
    float                   last      = -1.0F;
    bool                    canceled = false;
};

bool progress_trampoline(float progress, void* user_data) {
    auto* bridge = static_cast<ProgressBridge*>(user_data);
    if (bridge == nullptr) {
        return true;
    }
    // Asked first and on every tensor rather than on every whole percent: the
    // percent throttle exists so the screen is not redrawn a thousand times,
    // and a stop that waits for the next percent of a slow disk read is a stop
    // that takes seconds to be noticed.
    //
    // An empty std::function is a legal argument -- "load this, I do not care"
    // -- and calling one throws std::bad_function_call out through llama.cpp's
    // C boundary, where it surfaces as an unexplained "failed to load model".
    if (bridge->cancel != nullptr && *bridge->cancel && (*bridge->cancel)()) {
        bridge->canceled = true;
        return false;
    }
    if (bridge->progress == nullptr || !*bridge->progress) {
        return true;
    }
    // llama.cpp calls this per tensor, which is far more often than a terminal
    // can usefully redraw. Throttle to whole percent.
    if (progress - bridge->last >= 0.01F || progress >= 1.0F) {
        bridge->last = progress;
        (*bridge->progress)(progress);
    }
    return true;
}

llama_split_mode split_mode_from_string(const std::string& name) {
    if (name == "none")   { return LLAMA_SPLIT_MODE_NONE; }
    if (name == "row")    { return LLAMA_SPLIT_MODE_ROW; }
    if (name == "tensor") { return LLAMA_SPLIT_MODE_TENSOR; }
    return LLAMA_SPLIT_MODE_LAYER;
}

/// Bytes, with enough figures that two different amounts do not read the same.
/// "would put 15.5 GB on a card with 15.5 GB free" says nothing.
std::pair<std::string, std::string> two_amounts(std::uint64_t a, std::uint64_t b) {
    std::string first  = format::bytes(a);
    std::string second = format::bytes(b);
    if (first == second) {
        const auto gb = [](std::uint64_t bytes) {
            char text[32];
            std::snprintf(text, sizeof text, "%.2f GB", static_cast<double>(bytes) / (1ULL << 30));
            return std::string(text);
        };
        first  = gb(a);
        second = gb(b);
    }
    return {first, second};
}

/// How `params` shares its model out between `gpus`, by ggml device index: by
/// its split, all of it on the main card in "none", and by what each card has
/// free where neither says, which is llama.cpp's own rule. Nothing when no
/// card says what it has.
std::vector<float> shares_on(const std::vector<ComputeDevice>& gpus, const ModelParams& params) {
    if (params.split_mode != "none" && !params.tensor_split.empty()) {
        return params.tensor_split;
    }
    std::vector<float> shares;
    for (const ComputeDevice& gpu : gpus) {
        const auto index = static_cast<std::size_t>(std::max(0, gpu.index));
        shares.resize(std::max(shares.size(), index + 1), 0.0F);
        shares[index] = params.split_mode == "none" ? (gpu.index == params.main_gpu ? 1.0F : 0.0F)
                                                    : static_cast<float>(gpu.memory_free);
    }
    if (std::none_of(shares.begin(), shares.end(), [](float share) { return share > 0.0F; })) {
        shares.clear();
    }
    return shares;
}

/// What to do about a model that does not fit.
std::string advice(const ModelParams& params) {
    return params.vram_only ? "Lower \"Context\", or turn off \"Use dedicated VRAM only\"" : "Lower \"Context\"";
}

}  // namespace

/// Will this model fit in the free memory of the cards it would land on? Yes,
/// too, when there is nothing to check: no GPU, or a backend that does not
/// report its memory.
///
/// The figure is read from the model rather than guessed at. This used to be
/// the file size times a flat 1.25, which refused a 32 GB model on 34.8 GB of
/// free video memory: the allowance invented eight gigabytes of KV cache for a
/// model whose cache is under one. See model_shape.hpp.
///
/// `held` is what Crucible itself already has on the cards, and `holder` names
/// it -- the delegator, almost always. It is not subtracted, because whatever
/// is holding it is staying; it is named in the message, because on a machine
/// where a large expert only just fits, that share is the number the user can
/// actually act on.
detail::HeaderSays detail::header_says(const std::vector<ComputeDevice>& gpus, const ModelParams& params,
                                       std::uint64_t held, const std::string& holder) {
    const ModelShape shape = read_model_shape(params.path);
    if (shape.weights == 0 || gpus.empty()) {
        return {{}, true};
    }

    // Which cards this model would actually land on, which is not always all
    // of them: "single" mode, and a priority order that gives a card nothing,
    // both leave some out -- and counting memory the model will never be
    // allowed to touch is how a check like this waves through the case it
    // exists to catch.
    //
    // The shares are indexed by ggml device index, the same number as
    // ComputeDevice::index, and a zero share means "not used".
    const std::vector<float> split    = shares_on(gpus, params);
    const auto               share_of = [&split](const ComputeDevice& gpu) {
        const auto index = static_cast<std::size_t>(gpu.index);
        return index < split.size() ? split[index] : 0.0F;
    };
    std::vector<const ComputeDevice*> used;
    std::uint64_t available = 0;
    double        weight    = 0.0;   // total of the shares, to normalize by
    for (const ComputeDevice& gpu : gpus) {
        if (share_of(gpu) <= 0.0F) {
            continue;
        }
        used.push_back(&gpu);
        available += gpu.memory_free;
        weight += static_cast<double>(share_of(gpu));
    }
    if (available == 0 || weight <= 0.0) {
        // A backend that does not report free memory. Nothing to compare
        // against, so let the load proceed rather than refuse on a guess.
        return {{}, true};
    }

    // Weights, plus the cache at the context actually configured, plus what
    // the cards work in: what gets spread over them, what every card pays for
    // itself, and what the last one pays for the output. The masks are in the
    // second. With 512 MiB a card set aside for all of it, gpt-oss-20b at 128K
    // was put on two cards that had 118 MiB left once it was loaded, and its
    // first answer ended the program.
    const ModelFit      fit      = model_fit(params, used.size());
    const std::uint64_t per_card = shape.known ? fit.per_card : 0;
    const std::uint64_t needed   = fit.resident + per_card * used.size() + fit.output_extra;

    // What the header leaves open. A card without flash attention for heads
    // as wide as this model's has them write their scores out, and what a
    // graph works in beyond that is an allowance. So its yes is taken as it
    // is with room for the first, and for the allowance once more. Not for a
    // model whose buffers it does not know at all: one run in loops, one
    // whose layers read caches on other cards, one of which this is a part.
    ModelParams plain = params;
    plain.flash_attn  = false;
    const std::uint64_t doubt    = model_fit(plain, used.size()).per_card - fit.per_card + (512ULL << 20);
    const bool          can_tell = shape.known && !fit.units.empty() && !shape.looped && !shape.in_parts
                       && !(shape.shared_caches && used.size() > 1);
    bool sure = can_tell;

    // --- the tight card ----------------------------------------------------
    //
    // Asked per card, not in aggregate. Adding every card's free memory into
    // one number and comparing the whole model against it is a check that says
    // yes to a model which fits across the machine and overflows one card --
    // and overflowing one card is not a refusal, it is ggml calling abort()
    // with twenty-six gigabytes already uploaded, which takes the process with
    // it and leaves nothing on screen to say why.
    //
    // The reserve is a margin for a card whose free memory is still moving --
    // a compositor redrawing, a browser opening a video -- because the load
    // being checked takes the better part of a minute and the figure it was
    // planned from is stale by the time the weights land.
    //
    // Small on purpose. It was six percent of each card, which on this machine
    // is two and a third gigabytes across three cards, and that refused a model
    // that fits: the 56B needs 8.18 GB of a card with 8.41 free, and six
    // percent left it 7.71. A check that says no to something which would have
    // worked is worse than the abort it exists to prevent -- the abort is rare
    // and loud, the false refusal is quiet and happens every time.
    //
    // So the margin is what a desktop actually moves by, not a fraction of a
    // card, and the planner's own kCardHeadroom sits on top of it for the
    // arrangement it builds.
    constexpr std::uint64_t reserve = 128ULL << 20;

    // Layer by layer, where the header says what each weighs.
    //
    // A share of the total is right on average and wrong at the edges: the
    // last layer carries the output weights and is several times the size of
    // the others. Priority mode fills a card to the brim with the real layer
    // sizes, so a check that assumed every layer was average put more on that
    // card than the planner had -- and refused, in priority mode, a model that
    // loaded in even mode on the same three cards.
    std::vector<std::uint64_t> exact;   // bytes per device index, when known
    std::size_t holds_output = split.size();
    if (!fit.units.empty()) {
        const std::vector<int> counts = llama_layer_assignment(split, fit.units.size());
        exact.assign(split.size(), 0);
        std::size_t unit = 0;
        for (std::size_t device = 0; device < counts.size(); ++device) {
            for (int i = 0; i < counts[device] && unit < fit.units.size(); ++i, ++unit) {
                exact[device] += fit.units[unit];
                holds_output = device;
            }
        }
    }

    // More than all of them have free in weights alone, which are the file's
    // own figure, and no dry run finds fewer.
    const bool whole = params.n_gpu_layers < 0 || params.n_gpu_layers > static_cast<int>(shape.layers);
    const bool never = shape.known && whole && shape.card_weights() > available;

    for (const ComputeDevice* gpu : used) {
        const double share = static_cast<double>(share_of(*gpu)) / weight;
        const auto index = static_cast<std::size_t>(gpu->index);
        const std::uint64_t layers =
            index < exact.size()
                ? exact[index] + (index == holds_output ? fit.output_extra : 0)
                : static_cast<std::uint64_t>(static_cast<double>(fit.resident) * share);
        const std::uint64_t wants = layers + per_card;
        const std::uint64_t room  = gpu->memory_free > reserve ? gpu->memory_free - reserve : 0;
        sure = sure && wants + doubt <= room;
        if (wants <= room || never) {
            continue;
        }
        const std::string where = gpu->description.empty() ? gpu->name : gpu->description;
        const auto [put, free] = two_amounts(wants, gpu->memory_free);
        return {"would put " + put + " on " + where + ", which has " + free + " free. " + advice(params), false};
    }

    if (needed <= available) {
        return {{}, sure};
    }

    std::string detail;
    const std::uint64_t carded = shape.card_weights();
    if (shape.known && shape.kv_per_token > 0 && fit.resident > carded) {
        // Which part is too big matters: the weights cannot be changed, but
        // the context can, and it is the one number on the settings screen
        // that would make this fit.
        detail = " (" + format::bytes(carded) + " of weights plus " + format::bytes(fit.resident - carded) +
                 " of context at " + std::to_string(params.n_ctx) + " tokens)";
    }

    std::string where;
    for (const ComputeDevice* gpu : used) {
        if (!where.empty()) {
            where += " + ";
        }
        where += (gpu->description.empty() ? gpu->name : gpu->description);
    }

    const std::string held_by =
        held > 0 && !holder.empty() ? holder + " holds " + format::bytes(held) + " of it. " : std::string();
    return {"needs about " + format::bytes(needed) + " of video memory" + detail + " but only "
                + format::bytes(available) + " is free on " + where + ". " + held_by + advice(params),
            never};
}

namespace {

/// The projector beside a model file, when it has one: see projector_of.
std::filesystem::path find_projector(const std::string& model_path) {
    const std::filesystem::path model(model_path);
    std::vector<std::string>    files;
    std::error_code             ec;
    for (const auto& entry : std::filesystem::directory_iterator(model.parent_path(), ec)) {
        if (entry.is_regular_file(ec)) {
            files.push_back(entry.path().filename().string());
        }
    }
    const std::string found = projector_of(model.filename().string(), files);
    return found.empty() ? std::filesystem::path() : model.parent_path() / found;
}

/// Whether a direct-I/O load can be trusted on these devices.
///
/// Not on Vulkan. Direct I/O turns off memory-mapping, and without a mapping
/// llama.cpp uploads the weights through pinned buffers and waits on an event
/// for each one. On the Vulkan backend that wait never returns -- measured on
/// an NVIDIA driver, 2026-10-04: the load stops at whatever percentage the
/// first wait was reached, here 21%, inside
/// ggml_backend_vk_device_event_synchronize, and nothing short of killing the
/// process ends it. No progress callback fires while it waits, so Stop cannot
/// either.
///
/// A mapped load has none of that machinery and is what every other setting
/// already uses. What is given up is only the page-cache saving direct I/O
/// exists for; "Dedicated VRAM only" still refuses a model that will not fit,
/// which is the part of the setting that matters.
bool direct_io_safe(const std::vector<ComputeDevice>& gpus) {
    return std::none_of(gpus.begin(), gpus.end(), [](const ComputeDevice& gpu) {
        return format::to_lower(gpu.backend).find("vulkan") != std::string::npos;
    });
}

}  // namespace

double cached_share(const std::string& file) {
#if defined(__linux__) || defined(__APPLE__)
    // Asked of a mapping of the file, a page at a time (mincore). A mapping
    // shares the cache's own pages, so it counts whatever an earlier read or
    // load left there.
    const int fd = ::open(file.c_str(), O_RDONLY);
    if (fd < 0) {
        return -1.0;
    }
    struct stat about {};
    double share = -1.0;
    if (::fstat(fd, &about) == 0 && about.st_size > 0) {
        const auto size = static_cast<std::size_t>(about.st_size);
        void* mapped = ::mmap(nullptr, size, PROT_READ, MAP_SHARED, fd, 0);
        if (mapped != MAP_FAILED) {
            const auto page = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
            // A byte a page, unsigned on Linux and plain on macOS.
#if defined(__APPLE__)
            std::vector<char> resident((size + page - 1) / page);
#else
            std::vector<unsigned char> resident((size + page - 1) / page);
#endif
            if (::mincore(static_cast<char*>(mapped), size, resident.data()) == 0) {
                const auto held = std::count_if(resident.begin(), resident.end(), [](auto flags) {
                    return (static_cast<unsigned char>(flags) & 1U) != 0;
                });
                share = static_cast<double>(held) / static_cast<double>(resident.size());
            }
            ::munmap(mapped, size);
        }
    }
    ::close(fd);
    return share;
#else
    // Windows has no call that says which of a file's pages its cache holds.
    // QueryWorkingSetEx answers only for pages this process has touched.
    (void)file;
    return -1.0;
#endif
}

namespace {

/// A link whose speed the system does not say is taken for a fast one, as
/// every card was before links were read: what decides less than it would.
constexpr double kUnknownLinkGbps = 16.0;

/// What a disk is taken to read at, for weighing it against the links. This
/// machine's NVMe drive did 1.4 GB a second with direct I/O; newer ones do
/// several times that, and a guess on the fast side reads fewer loads past
/// the page cache, which is the cautious direction.
constexpr double kDiskGbps = 2.0;

/// Seconds `bytes` of weights take over the links to the cards `params`
/// divides them between: by its split, on its one card, or, with no split,
/// as llama.cpp divides by what each card has free.
double upload_seconds(const ModelParams& params, std::uint64_t bytes, const std::vector<ComputeDevice>& gpus) {
    double weight = 0.0;
    const auto share_of = [&params, &gpus](const ComputeDevice& gpu) -> double {
        if (params.split_mode == "none" || gpus.size() == 1) {
            return gpu.index == params.main_gpu || gpus.size() == 1 ? 1.0 : 0.0;
        }
        if (params.tensor_split.empty()) {
            return static_cast<double>(gpu.memory_free);
        }
        const auto index = static_cast<std::size_t>(gpu.index);
        return index < params.tensor_split.size() ? static_cast<double>(params.tensor_split[index]) : 0.0;
    };
    for (const ComputeDevice& gpu : gpus) {
        weight += share_of(gpu);
    }
    double seconds = 0.0;
    for (const ComputeDevice& gpu : gpus) {
        if (weight > 0.0) {
            const double gbps = gpu.link_gbps > 0.0 ? gpu.link_gbps : kUnknownLinkGbps;
            seconds += static_cast<double>(bytes) * share_of(gpu) / weight / 1e9 / gbps;
        }
    }
    return seconds;
}

/// Seconds to put `model` back where it is now: over the links to its cards,
/// and off the disk as well when the page cache does not hold its file. What
/// freeing it costs the next prompt for it.
double reload_seconds(const LoadedModel& model) {
    double seconds = 0.0;
    for (const ComputeDevice& card : gpu_devices()) {
        const auto index = static_cast<std::size_t>(card.index);
        if (index < model.on_cards().size()) {
            const double gbps = card.link_gbps > 0.0 ? card.link_gbps : kUnknownLinkGbps;
            const double one  = static_cast<double>(model.on_cards()[index]) / 1e9 / gbps;
            // All at once by Crucible's loader, one after another by
            // llama.cpp's.
            seconds = weights::available() ? std::max(seconds, one) : seconds + one;
        }
    }
    std::error_code ec;
    const std::uintmax_t size   = std::filesystem::file_size(model.path(), ec);
    const double         cached = cached_share(model.path());
    if (!ec && cached >= 0.0 && cached < 0.8) {
        seconds = std::max(seconds, static_cast<double>(size) / 1e9 / kDiskGbps);
    }
    return seconds;
}

/// How long an expert has to take to load again before the delegator routes
/// from the processor rather than push it out: about what a route there
/// takes. On this machine the 2.6B delegator routed from the processor in
/// four to six seconds, where a 30 GB expert took thirty to load back over
/// one-lane links; one that comes back from memory over sixteen lanes in a
/// second is cheaper to load again than to route around.
constexpr double kReloadWorthKeeping = 5.0;

/// Whether `params` loads faster read past the page cache than mapped.
///
/// A mapped load reads the whole file into the page cache before the first
/// byte goes to a card (llama.cpp maps it with MAP_POPULATE), and reads it a
/// page fault at a time: 0.8 GB a second from a disk that does 1.4 with the
/// large reads direct I/O makes, and then the upload, after all of it. Direct
/// I/O reads in 64 MiB pieces and sends each to its card while the next is
/// read, so the disk and the links work at once: gpt-oss-20b came off this
/// machine's disk in 13.6 s rather than 22.8, a 31 GB model in 35 rather than
/// 73, the delegator in 7.2 rather than 12.7.
///
/// What it gives up is the copy a mapped load leaves in the page cache, and
/// that is worth keeping when a load of the same file will find it there
/// and be faster for it. So a file that is mostly cached already is mapped,
/// and one that is not is read directly only when a copy would not help: it
/// is too large to stay cached -- and reading it directly keeps it from
/// pushing out the smaller ones that would -- or its layers go over links
/// slower than the disk, which a cached copy does not make any faster. A
/// small model bound for a card on sixteen lanes is still mapped: cold, it
/// loads a second or two slower, and every load after comes from memory.
///
/// Only where llama.cpp's direct I/O is real (see kDirectIoReal) and the page
/// cache can be asked about, and not on Vulkan: see direct_io_safe.
bool reads_faster_direct(const ModelParams& params, const std::vector<ComputeDevice>& gpus, double cached) {
    if (!kDirectIoReal || gpus.empty() || !direct_io_safe(gpus) || cached < 0.0 || cached >= 0.8) {
        return false;
    }
    std::error_code ec;
    const std::uintmax_t size = std::filesystem::file_size(params.path, ec);
    std::uint64_t used  = 0;
    std::uint64_t total = 0;
    if (ec || !util::system_memory(used, total)) {
        return false;
    }
    const bool too_large = size > total / 2;
    const bool by_links  = upload_seconds(params, size, gpus) > static_cast<double>(size) / 1e9 / kDiskGbps;
    return too_large || by_links;
}

/// Whether Prefetch makes a cold mapped load faster here, which is where the
/// load reads its file in from one thread before it goes on.
///
/// Linux, where llama.cpp maps the file with MAP_POPULATE, and macOS, where
/// it asks madvise(MADV_WILLNEED) of the whole file. Since macOS 15.4 the
/// kernel answers that by faulting every page in, a megabyte at a time,
/// passing over those a reader already has under way (vm_map_willneed).
/// Before 15.4 it read the first megabyte only, and the rest waited for the
/// weights' first use after the load, so the readers, stopped with it, read
/// little there. Not Windows, where llama.cpp has the system read the
/// mapping in ahead of the load (PrefetchVirtualMemory), in large pieces
/// several at a time, which is all the readers would add.
#if defined(__linux__) || defined(__APPLE__)
constexpr bool kPrefetchHelps = true;
#else
constexpr bool kPrefetchHelps = false;
#endif

/// Readers that bring a file into the page cache while a mapped load of it
/// runs, stopped when this goes.
///
/// A mapped load faults the file in a page at a time from one thread, which
/// this machine's disk served at 0.83 GB a second; four readers of 16 MiB
/// pieces at once had it at 1.17, and the mapped load finds its pages
/// waiting. Only where that is how a mapped load reads (see kPrefetchHelps).
/// Elsewhere this does nothing.
class Prefetch {
public:
    explicit Prefetch(const std::string& file) {
#if defined(__linux__) || defined(__APPLE__)
        fd_ = ::open(file.c_str(), O_RDONLY);
        struct stat about {};
        if (fd_ < 0 || ::fstat(fd_, &about) != 0) {
            return;
        }
        const auto size = static_cast<std::uint64_t>(about.st_size);
        constexpr std::uint64_t piece   = 16ULL << 20;
        constexpr int           readers = 4;
        for (int k = 0; k < readers; ++k) {
            readers_.emplace_back([this, k, size] {
                std::vector<char> buffer(piece);
                for (std::uint64_t at = static_cast<std::uint64_t>(k) * piece; at < size && !stop_.load();
                     at += readers * piece) {
                    if (::pread(fd_, buffer.data(), buffer.size(), static_cast<off_t>(at)) <= 0) {
                        return;
                    }
                }
            });
        }
#else
        (void)file;
#endif
    }

    ~Prefetch() {
#if defined(__linux__) || defined(__APPLE__)
        stop_.store(true);
        for (std::thread& reader : readers_) {
            reader.join();
        }
        if (fd_ >= 0) {
            ::close(fd_);
        }
#endif
    }

    Prefetch(const Prefetch&)            = delete;
    Prefetch& operator=(const Prefetch&) = delete;

private:
    // Linux's and macOS's alone, so Windows keeps no fields it never uses.
#if defined(__linux__) || defined(__APPLE__)
    std::atomic<bool>        stop_{false};
    std::vector<std::thread> readers_;
    int                      fd_ = -1;
#endif
};

}  // namespace

namespace {

/// Whether Crucible reads the weights of this load itself, which fills every
/// card at once and asks the disk for several pieces at a time. Only for a
/// model that is all on the cards. One that leaves layers to the processor is
/// mapped, so that they are the page cache's copy and not one of their own.
bool reads_itself(const ModelParams& params, const std::vector<ComputeDevice>& gpus) {
    // The way back, for a machine it does not suit and for timing one against
    // the other.
    static const bool plain = [] {
        const char* const set = std::getenv("CRUCIBLE_PLAIN_LOADS");
        return set != nullptr && *set != '\0' && std::string_view(set) != "0";
    }();
    if (plain || !weights::available() || params.on_processor || gpus.empty() || params.split_mode == "row") {
        return false;
    }
    if (params.n_gpu_layers < 0) {
        return true;
    }
    const auto layers = static_cast<int>(params.path.empty() ? 0 : read_model_shape(params.path).layers);
    return layers > 0 && params.n_gpu_layers > layers;
}

}  // namespace

FileRead reading_for(const ModelParams& params, const std::vector<ComputeDevice>& gpus, double cached) {
    if (reads_itself(params, gpus)) {
        return FileRead::Own;
    }
    if (!params.on_processor && direct_io_safe(gpus) && reads_faster_direct(params, gpus, cached)) {
        return FileRead::Direct;
    }
    return kPrefetchHelps && cached >= 0.0 && cached < 0.8 ? FileRead::Prefetched : FileRead::Mapped;
}

bool flash_attention_outright(const ModelParams& params) {
    return params.flash_attn && !params.path.empty() && read_model_shape(params.path).looped;
}

namespace {

int resolve_threads(int configured) {
    if (configured > 0) {
        return configured;
    }
    const unsigned hardware = std::thread::hardware_concurrency();
    // Physical cores generally beat logical ones for GGML; halving is a decent
    // approximation without probing topology.
    return hardware > 1 ? static_cast<int>(hardware / 2) : 1;
}

/// The threads a prompt is read with on the processor. Reading a prompt is
/// arithmetic, not waiting on memory as writing a token is, and takes every
/// core there is: half the threads leaves the efficiency cores of a hybrid
/// processor out, three quarters takes them in. On an i7-14700K, 28 threads,
/// the delegator read 821 tokens in 12.6 s with 14 and in 9.4 with 20; all
/// 28 were no faster than 20.
int resolve_batch_threads(int configured) {
    if (configured > 0) {
        return configured;
    }
    const unsigned hardware = std::thread::hardware_concurrency();
    return std::max(resolve_threads(0), static_cast<int>(hardware * 3 / 4));
}

/// The llama.cpp model parameters of a load, and the lists they point into,
/// which have to outlive the load.
struct LoadParams {
    llama_model_params              model = llama_model_default_params();
    std::vector<float>              split;
    std::vector<ggml_backend_dev_t> devices;
};

/// The cards of `gpus` that `params` puts something on, by its split. All of
/// them where llama.cpp divides the model itself.
std::vector<ComputeDevice> cards_in_use(const std::vector<ComputeDevice>& gpus, const ModelParams& params) {
    std::vector<ComputeDevice> used;
    for (const ComputeDevice& gpu : gpus) {
        const auto index = static_cast<std::size_t>(gpu.index);
        const bool here  = params.split_mode == "none"  ? gpu.index == params.main_gpu
                         : params.split_mode != "layer" ? true
                         : params.tensor_split.empty()  ? true
                                                        : index < params.tensor_split.size()
                                                              && params.tensor_split[index] > 0.0F;
        if (here) {
            used.push_back(gpu);
        }
    }
    return used.empty() ? gpus : used;
}

/// The parameters a load of `params` uses on `gpus`.
LoadParams load_params_for(const ModelParams& params, const std::vector<ComputeDevice>& gpus) {
    LoadParams out;
    if (params.on_processor) {
        // No devices at all, rather than none of the layers: with the cards
        // listed, llama.cpp still reserves a compute buffer on them and sends
        // a long prompt's work there, copying the weights over for it.
        out.devices.push_back(nullptr);
        out.model.devices      = out.devices.data();
        out.model.n_gpu_layers = 0;
        return out;
    }
    out.model.n_gpu_layers = params.n_gpu_layers;
    out.model.split_mode   = split_mode_from_string(params.split_mode);

    // Only the cards it is on. Given all of a machine's, llama.cpp takes a
    // model on one of them for one on several: it kept four copies of every
    // mask (see input_copies), 830 MiB more on the card for gpt-oss-20b at
    // 128K, and started each of the others to put nothing there, 150 ms.
    //
    // An integrated GPU is not one of Crucible's cards. With nothing else in
    // the machine there is none to name, and llama.cpp picks for itself.
    const std::vector<ComputeDevice>      used   = cards_in_use(gpus, params);
    const std::vector<ggml_backend_dev_t> listed = RuntimeRegistry::devices();
    for (const ComputeDevice& gpu : used) {
        const auto index = static_cast<std::size_t>(gpu.index);
        if (index < listed.size() && listed[index] != nullptr) {
            out.devices.push_back(listed[index]);
        }
    }
    if (!used.empty() && out.devices.size() == used.size()) {
        out.devices.push_back(nullptr);
        out.model.devices = out.devices.data();
    }
    const std::vector<ComputeDevice>& given = out.model.devices != nullptr ? used : gpus;

    // Translated at the boundary: Crucible plans in ggml device-index space --
    // what /devices prints and what the priority order names -- and llama.cpp
    // reads an array indexed by position among the GPUs it was given, sized to
    // llama_max_devices(). See llama_tensor_split. Where neither the config
    // nor a plan divides the model it is given llama.cpp's own rule, worked
    // out from `gpus`: a dry run is asked about cards as they would be, and a
    // load divides as the dry run it was judged by did.
    out.split = llama_tensor_split(given, given.size() > 1 ? shares_on(gpus, params) : params.tensor_split);
    if (!out.split.empty()) {
        out.model.tensor_split = out.split.data();
    }
    out.model.main_gpu = llama_main_gpu(given, params.main_gpu);

    // Keep the weights off the host. `no_host` drops the pinned staging buffer
    // llama.cpp would otherwise keep in RAM for transfers to the card.
    out.model.no_host = params.no_host;
    return out;
}

/// llama.cpp's micro-batch, the most a card computes at once, and how many
/// of them one decode is handed. See context_params_for.
constexpr int kMicroBatch   = 512;
constexpr int kMicroBatches = 4;

llama_context_params context_params_for(const ModelParams& params) {
    llama_context_params context_params = llama_context_default_params();
    context_params.n_ctx           = static_cast<std::uint32_t>(std::max(0, params.n_ctx));
    // What the cards compute at once, the micro-batch, is what it always was:
    // Batch, up to llama.cpp's 512. What one decode is handed is four of
    // them, as llama-server hands it. A long prompt is read in a quarter of
    // the decodes, a few percent sooner (gpt-oss and LFM2.5 over a 5060 Ti
    // and a 3060, 8K tokens: 3%), and on cards that copy to each other
    // directly llama.cpp pipelines the four, the first card starting the
    // next while the second finishes this one. It costs no memory, measured
    // on the same cards: the compute buffers are the micro-batch's.
    const int micro = std::clamp(params.n_batch, 1, kMicroBatch);
    context_params.n_ubatch        = static_cast<std::uint32_t>(micro);
    context_params.n_batch         = static_cast<std::uint32_t>(std::max(params.n_batch, micro * kMicroBatches));
    // Room for the outputs a pass asks for, and not for one of every token,
    // which is llama.cpp's default: gpt-oss-20b worked in 431 MiB of its card
    // at 8K and works in 106, Qwen3-0.6B in 313 and in 34.
    context_params.n_outputs_max   = static_cast<std::uint32_t>(outputs_at_once(params.sequences));
    context_params.n_threads       = resolve_threads(params.n_threads);
    context_params.n_threads_batch = resolve_batch_threads(params.n_threads);
    context_params.flash_attn_type = !params.flash_attn                ? LLAMA_FLASH_ATTN_TYPE_DISABLED
                                   : flash_attention_outright(params) ? LLAMA_FLASH_ATTN_TYPE_ENABLED
                                                                      : LLAMA_FLASH_ATTN_TYPE_AUTO;
    // llama.cpp's default is the whole context on every layer; see
    // ModelParams::window_cache for when it is not.
    context_params.swa_full = !params.window_cache;
    // The delegator's extra sequences share the one cache: each branches off
    // the conversation's and adds a token or two of its own. Kept apart
    // instead, llama.cpp gives each an equal share of the context, which is
    // what the Bench's questions want. See ModelParams::own_caches.
    context_params.n_seq_max  = static_cast<std::uint32_t>(std::max(1, params.sequences));
    context_params.kv_unified = params.sequences > 1 && !params.own_caches;
    return context_params;
}

/// A context on `model` as context_params_for has it, unless the model
/// attends both ways: one whose file says `<arch>.attention.causal` is
/// false, or whose architecture is made so. llama.cpp reads every decode of
/// such a model in one micro-batch and asserts that none is larger
/// (llama-context.cpp, decode), so a decode of four micro-batches, any
/// prompt of more than 512 tokens, ended the program. Only a context can say
/// which it is, so one that attends both ways is made again with a decode of
/// one micro-batch.
llama_context* context_for(llama_model* model, const ModelParams& params) {
    llama_context_params context_params = context_params_for(params);
    llama_context*       ctx            = llama_init_from_model(model, context_params);
    if (ctx != nullptr && !llama_get_causal_attn(ctx) && llama_n_batch(ctx) > llama_n_ubatch(ctx)) {
        context_params.n_batch = llama_n_ubatch(ctx);
        llama_free(ctx);
        ctx = llama_init_from_model(model, context_params);
    }
    return ctx;
}

/// How many labels the delegator scores side by side, each on a sequence of
/// its own: see LoadedModel::score_labels. Sixteen covers most rosters in a
/// single decode. A model with a recurrent state keeps a copy of it for every
/// sequence, so one with a large state gets fewer, to hold those copies under
/// 64 MiB -- and never fewer than one.
int scoring_branches(const ModelParams& params) {
    const std::uint64_t state = read_model_shape(params.path).state_bytes();
    if (state == 0) {
        return 16;
    }
    return static_cast<int>(std::clamp<std::uint64_t>((64ULL << 20) / state, 1, 16));
}

/// What a context has on each card, by ggml device index, in llama.cpp's own
/// figures: what a load would put there, for a dry run's, and what a model
/// holds there, for a loaded one's.
std::vector<CardNeed> cards_of(llama_context* ctx) {
    const std::vector<ggml_backend_dev_t> devices = RuntimeRegistry::devices();
    std::vector<CardNeed> need(devices.size());
    for (const auto& [type, bytes] : llama_get_memory_breakdown(ctx)) {
        if (ggml_backend_buft_is_host(type)) {
            continue;   // system memory, not a card's
        }
        const ggml_backend_dev_t device = ggml_backend_buft_get_device(type);
        for (std::size_t i = 0; i < need.size(); ++i) {
            if (devices[i] == device) {
                need[i].weights += bytes.model;
                need[i].cache   += bytes.context;
                need[i].compute += bytes.compute;
                break;
            }
        }
    }
    return need;
}

/// A model and a context of it as `load` and `params` say, with nothing
/// allocated for either, and what they would put on each card. Empty when
/// llama.cpp does not make them.
std::vector<CardNeed> dry_load(const ModelParams& params, const llama_model_params& load) {
    llama_model* model = llama_model_load_from_file(params.path.c_str(), load);
    if (model == nullptr) {
        return {};
    }
    std::vector<CardNeed> need;
    if (llama_context* ctx = context_for(model, params); ctx != nullptr) {
        need = cards_of(ctx);
        llama_free(ctx);
    }
    llama_model_free(model);
    return need;
}

/// What a load of `params` would put on each card, by ggml device index, in
/// llama.cpp's own figures.
///
/// A dry run: with no_alloc, llama.cpp places every tensor, sizes the cache
/// and reserves the compute graph exactly as the load will, and allocates
/// none of it. Empty when the dry run could not be made -- an architecture
/// this llama.cpp does not know, say -- and the real load then says why.
std::vector<CardNeed> measured_need(const ModelParams& params,
                                    const std::vector<ComputeDevice>& gpus) {
    // The dry run walks ggml's device lists: see ModelHost::load.
    const RuntimeRegistry::Reading reading;
    LoadParams                     load  = load_params_for(params, gpus);
    const ModelShape               shape = read_model_shape(params.path);

    // Made once per arrangement: a load is judged by one after another, and
    // the same model loaded again the same way, as a swap back to it is,
    // needs none of them again. Nothing in one depends on what is free on the
    // cards, only on what is asked of them, and that is the key: the file as
    // it is on disk, the context, and where each layer goes.
    std::error_code ec;
    std::string key = params.path + '\n' + std::to_string(std::filesystem::file_size(params.path, ec)) + '\n'
                    + std::to_string(static_cast<long long>(
                          std::filesystem::last_write_time(params.path, ec).time_since_epoch().count()))
                    + '\n' + std::to_string(params.n_ctx) + ' ' + std::to_string(params.n_batch) + ' '
                    + std::to_string(params.n_gpu_layers) + ' ' + std::to_string(params.sequences) + ' '
                    + std::to_string(load.model.main_gpu) + ' ' + params.split_mode
                    + (params.flash_attn ? " flash" : " plain") + (params.window_cache ? " window" : " whole")
                    + (params.own_caches ? " own" : " shared") + (params.no_host ? " no-host" : " host")
                    + (params.on_processor ? " processor" : "") + '\n';
    if (params.split_mode == "layer" && !shape.units.empty()) {
        // The layers each card gets, which many a split comes to.
        const std::size_t units = params.n_gpu_layers < 0
                                      ? shape.units.size()
                                      : std::min(shape.units.size(), static_cast<std::size_t>(params.n_gpu_layers));
        for (const int count : llama_layer_assignment(load.split, units)) {
            key += std::to_string(count) + ' ';
        }
    } else {
        for (const float share : load.split) {
            std::uint32_t bits = 0;   // exactly, where printing it would round
            std::memcpy(&bits, &share, sizeof bits);
            key += std::to_string(bits) + ' ';
        }
    }
    for (const ComputeDevice& gpu : cards_in_use(gpus, params)) {
        key += '\n' + gpu.name;
    }
    static std::mutex                                   mutex;
    static std::map<std::string, std::vector<CardNeed>> made;
    static std::set<std::string>                        wordy;   // architectures that want their vocabulary
    bool wordless = shape.vocab > 0 && !shape.arch.empty();
    {
        const std::lock_guard<std::mutex> lock(mutex);
        if (const auto found = made.find(key); found != made.end()) {
            return found->second;
        }
        wordless = wordless && wordy.count(shape.arch) == 0;
    }

    const trial::Step step("weighing " + std::filesystem::path(params.path).filename().string());
    load.model.no_alloc  = true;
    load.model.load_mode = LLAMA_LOAD_MODE_NONE;

    // Without its vocabulary, but for how many words there are, which is all
    // of it the buffers depend on. Reading it is most of what a dry run took:
    // 77 ms rather than 20 on average over 63 models here, every figure the
    // same, and 300 rather than 70 for gpt-oss-20b. One of them, Inkling,
    // does not load without, and is given it.
    std::vector<CardNeed> need;
    if (wordless) {
        std::array<llama_model_kv_override, 3> without{};   // the last, all zeros, ends the list
        without[0].tag = LLAMA_KV_OVERRIDE_TYPE_STR;
        std::snprintf(without[0].key, sizeof without[0].key, "tokenizer.ggml.model");
        std::snprintf(without[0].val_str, sizeof without[0].val_str, "none");
        without[1].tag     = LLAMA_KV_OVERRIDE_TYPE_INT;
        without[1].val_i64 = static_cast<std::int64_t>(shape.vocab);
        std::snprintf(without[1].key, sizeof without[1].key, "%s.vocab_size", shape.arch.c_str());
        load.model.kv_overrides = without.data();
        need                    = dry_load(params, load.model);
        load.model.kv_overrides = nullptr;
    }
    const bool again = need.empty();
    if (again) {
        need = dry_load(params, load.model);
    }

    const std::lock_guard<std::mutex> lock(mutex);
    if (wordless && again && !need.empty()) {
        wordy.insert(shape.arch);
    }
    if (need.empty()) {
        return {};   // asked again next time: a runtime installed since may know it
    }
    if (made.size() >= 256) {
        made.clear();
    }
    made.emplace(std::move(key), need);
    return need;
}

/// What a backend takes on a card beyond the buffers llama.cpp reports, which
/// is the one thing a dry run cannot see: the pool its kernels draw scratch
/// space from, cuBLAS's workspace, its graphs. Measured on NVIDIA cards,
/// 2026-10-23, through a 1024-token prompt and a reply: Vulkan took 45 MB a
/// card with a 33 GB model, CUDA 14 to 110 MB with gpt-oss-20b and a 1.2B.
/// CUDA's own context, 130 to 160 MB, is not in that: it exists before the
/// free memory is read, so the figure already leaves it out. About twice
/// the worst seen.
std::uint64_t runtime_allowance(const ComputeDevice& gpu) {
    const std::string backend = format::to_lower(gpu.backend);
    if (backend.find("vulkan") != std::string::npos) {
        return 128ULL << 20;
    }
    return 256ULL << 20;   // CUDA, and the ones not measured: Metal, ROCm, SYCL
}

/// What a load leaves free on a card for it to go well: what the backend takes
/// for itself, and the margin the header's answer keeps for a desktop that
/// moves, which a plan from a dry run's figures aims at as well.
std::uint64_t comfortable(const ComputeDevice& gpu) { return runtime_allowance(gpu) + kMeasuredHeadroom; }

/// Why `need`, a dry run's figures for `params`, does not fit `gpus` with
/// `spare` left on each, or nothing when it does.
std::string measured_shortfall(const std::vector<CardNeed>& need, const std::vector<ComputeDevice>& gpus,
                               const ModelParams& params, std::uint64_t held = 0, const std::string& holder = {},
                               const std::function<std::uint64_t(const ComputeDevice&)>& spare = comfortable) {
    for (const ComputeDevice& gpu : gpus) {
        // A card that reports no memory at all cannot be judged; one that
        // reports none free is full.
        const auto index = static_cast<std::size_t>(gpu.index);
        if (index >= need.size() || need[index].total() == 0 || gpu.memory_total == 0) {
            continue;
        }
        const std::uint64_t wants = need[index].total() + spare(gpu);
        if (wants <= gpu.memory_free) {
            continue;
        }
        const auto [put, free] = two_amounts(wants, gpu.memory_free);
        const std::string where = gpu.description.empty() ? gpu.name : gpu.description;
        const std::string held_by =
            held > 0 && !holder.empty() ? holder + " holds " + format::bytes(held) + " of the cards. " : std::string();
        return "would put " + put + " on " + where + ", which has " + free + " free. " + held_by + advice(params);
    }
    return {};
}

/// Why `params`, divided as they say, do not fit `cards`, or nothing when
/// they do.
///
/// llama.cpp says, from a dry run. The header answers for nothing, and for
/// itself where a dry run could not change it; otherwise its yes was wrong
/// for some models, which filled a card to the brim and ended the program at
/// the first answer, and its no for others, which had been counted too wide.
/// It is asked alone where no dry run can be made. `need` is the dry run made
/// already, or where to leave the one made here.
std::string shortfall(const std::vector<ComputeDevice>& cards, const ModelParams& params,
                      std::uint64_t held = 0, const std::string& holder = {},
                      std::vector<CardNeed>* need = nullptr) {
    std::vector<CardNeed> made;
    std::vector<CardNeed>& figures = need != nullptr ? *need : made;
    detail::HeaderSays header;
    if (figures.empty()) {
        header = detail::header_says(cards, params, held, holder);
        if (header.sure) {
            return header.shortfall;
        }
        figures = measured_need(params, cards);
    }
    return figures.empty() ? header.shortfall : measured_shortfall(figures, cards, params, held, holder);
}

/// Whether a card with no room left refuses a buffer. The others have the
/// system's memory take what does not fit, and run on at its pace.
bool refuses_when_full([[maybe_unused]] const ComputeDevice& gpu) {
#if defined(__linux__)
    const std::string backend = format::to_lower(gpu.backend);
    return backend.find("cuda") != std::string::npos || backend.find("rocm") != std::string::npos;
#else
    return false;
#endif
}

/// The most any of `gpus` takes beyond the buffers llama.cpp reports.
std::uint64_t runtime_allowance(const std::vector<ComputeDevice>& gpus) {
    std::uint64_t most = 0;
    for (const ComputeDevice& gpu : gpus) {
        most = std::max(most, runtime_allowance(gpu));
    }
    return most;
}

#if defined(CRUCIBLE_HAS_MTMD)
/// What mtmd's own dry run says of a projector on the device asked about, the
/// processor for none: what it would hold there, and how it reads a picture.
/// mtmd_get_memory_usage builds the projector without reading its weights and
/// reserves the buffers it encodes a picture in, as llama-server does before
/// it places one, in 7 to 18 ms on the processor and 9 to 110 on a card. It
/// is the part of mtmd's API marked unstable, which costs little for the
/// reason llama-ext.h does: the tag is pinned. Asked of a card it allocates
/// there for real, and a card without room for the weights ends the program
/// as a load would, so it is only asked of one the processor's figures say
/// has that room.
struct ProjectorDryRun {
    std::uint64_t bytes       = 0;      ///< on the device asked about, or 0 when mtmd could not say
    int           most_tokens = -1;     ///< the most a picture takes, when pictures come in any size
    bool          whole       = false;  ///< a picture is read with attention both ways
};

ProjectorDryRun dry_run(const std::filesystem::path& file, mtmd_context_params vision, ggml_backend_dev_t device) {
    vision.use_gpu = device != nullptr;
    vision.device  = device;
    const mtmd_memory_usage usage = mtmd_get_memory_usage(file.string().c_str(), vision);
    ProjectorDryRun out;
    out.most_tokens = usage.image_max_tokens;
    out.whole       = usage.use_non_causal;
    for (const auto& [where, bytes] : usage.backend_mem_usage) {
        if (device == nullptr || where == device) {
            out.bytes += bytes;
        }
    }
    return out;
}

/// The card a projector of `file` goes on: the one with the most memory free
/// once the model is on the cards, when what the projector takes fits there.
/// None, so the processor, when no card has that. Left to itself, clip asks
/// the first card for the weights whatever is on it, and on a full one
/// llama.cpp b11846 aborts the whole program rather than say no (clip.cpp,
/// load_tensors). A 27B vision model loaded after others did just that, at
/// 100%.
///
/// What it takes is mtmd's own figure, asked of the card once the
/// processor's says the card has room, and what a dry run cannot see: the
/// backend's scratch space (runtime_allowance) and, where pictures come in
/// any size, one larger than the picture the dry run encodes. Measured on an
/// RTX 4070, 2026-11-10, against the card's free memory, with CUDA and with
/// Vulkan: each projector took what its dry run said, within 8 MiB. With
/// Gemma 3's, whose pictures are all one size, a picture then took 55 to 78
/// MiB more. With the others the largest picture took close to twice the
/// buffers their dry runs had: Qwen3.8's 4096 tokens 457 MiB where they had
/// 248, Gemma 4 E2B's 1089 tokens 406 where they had 202. So the buffers
/// again twice over, and the scratch space. The weights are what a dry run
/// that encodes nothing says, not the file's size: Gemma 4 12B's are 253 MiB
/// of a 152 MiB file. A projector mtmd cannot measure gets the margin 0.9.8
/// guessed, a quarter on top of the file and half a gigabyte.
ggml_backend_dev_t projector_card(const std::filesystem::path& file, const mtmd_context_params& vision,
                                  const ProjectorDryRun& processor) {
    const std::vector<ggml_backend_dev_t> listed = RuntimeRegistry::devices();
    std::optional<ComputeDevice> best;
    for (const ComputeDevice& card : gpu_devices()) {
        const auto at = static_cast<std::size_t>(card.index);
        if (at < listed.size() && listed[at] != nullptr && card.memory_free > (best ? best->memory_free : 0)) {
            best = card;
        }
    }
    if (!best) {
        return nullptr;
    }
    ggml_backend_dev_t card = listed[static_cast<std::size_t>(best->index)];
    if (processor.bytes == 0) {
        std::error_code ec;
        const std::uint64_t size = std::filesystem::file_size(file, ec);
        return !ec && size > 0 && best->memory_free >= size + size / 4 + (512ULL << 20) ? card : nullptr;
    }
    mtmd_context_params bare = vision;
    bare.warmup = false;
    const std::uint64_t weights = dry_run(file, bare, nullptr).bytes;
    // The same margin measured_shortfall keeps for a desktop that moves.
    const std::uint64_t reserve = kMeasuredHeadroom;
    const auto          wants   = [&](std::uint64_t figure) {
        const std::uint64_t buffers = figure > weights ? figure - weights : 0;
        const std::uint64_t larger  = processor.most_tokens > 0 ? 2 * buffers : 0;
        return figure + larger + runtime_allowance(*best) + reserve;
    };
    if (best->memory_free < wants(processor.bytes)) {
        return nullptr;
    }
    // The card's own figure, which a backend without flash attention for the
    // projector's heads would put well above the processor's. The larger of
    // the two, in case the card's buffers could not be had for the dry run.
    const ProjectorDryRun there = dry_run(file, vision, card);
    return best->memory_free >= wants(std::max(there.bytes, processor.bytes)) ? card : nullptr;
}
#endif

/// Whether the window cache could decide if `params` fits: a model with
/// sliding-window layers, all of it bound for cards that say what they have
/// free. With layers left on the processor that is a different question, and
/// the whole cache stays.
bool window_could_help(const ModelParams& params, const std::vector<ComputeDevice>& gpus) {
    if (params.window_cache) {
        return false;
    }
    const ModelShape shape = read_model_shape(params.path);
    if (!shape.known || shape.window == 0) {
        return false;
    }
    if (params.n_gpu_layers >= 0 && params.n_gpu_layers < static_cast<int>(shape.layers)) {
        return false;
    }
    return std::any_of(gpus.begin(), gpus.end(),
                       [](const ComputeDevice& gpu) { return gpu.memory_total > 0; });
}

/// Whether `params` divides its model between cards by a plan of Crucible's
/// own -- even or priority mode, by layer, over more than one card -- rather
/// than keeping it on one, or leaving it to llama.cpp in auto mode.
bool divided(const ModelParams& params, const GpuConfig& gpu) {
    const GpuSplitMode mode = split_policy(gpu, params, gpu_devices()).mode;
    if ((mode != GpuSplitMode::Even && mode != GpuSplitMode::Priority) || params.split_mode != "layer") {
        return false;
    }
    return std::count_if(params.tensor_split.begin(), params.tensor_split.end(),
                         [](float share) { return share > 0.0F; }) > 1;
}

/// A line of Crucible's own in the llama.cpp log, where a load's other
/// decisions are.
void note(const std::string& line) { log::note(line); }

/// `params` divided over `cards` as refresh_gpu_split divides it over the
/// cards as they are: for the cards as they would be, with memory given back
/// to them or set aside on them. From `fit` when there is one, and from the
/// header when not.
ModelParams planned_on(ModelParams params, const GpuConfig& gpu, const std::vector<ComputeDevice>& cards,
                       const ModelFit* fit = nullptr) {
    const SplitPolicy policy = split_policy(gpu, params, cards);
    if (cards.empty() || policy.mode == GpuSplitMode::Auto) {
        return params;
    }
    const GpuPlan plan = fit != nullptr
                             ? plan_gpu_split(policy.mode, cards, policy.order, gpu.main_gpu, *fit)
                             : plan_from_header(policy.mode, cards, policy.order, gpu.main_gpu, params);
    if (!plan.split.empty()) {
        params.tensor_split  = plan.split;
        params.main_gpu      = gpu.main_gpu;
        params.split_planned = true;
    }
    return params;
}

/// `cards` as a plan sees them once the desktop's card gives up its room
/// (kDisplayRoom), as if none of them drew the desktop.
std::vector<ComputeDevice> without_room(std::vector<ComputeDevice> cards) {
    for (ComputeDevice& card : cards) {
        card.display = false;
    }
    return cards;
}

/// The last `count` of `fit`'s units, the ones a load with `count` layers on
/// the cards puts there, since llama.cpp leaves the first ones on the
/// processor.
ModelFit last_units(const ModelFit& fit, int count) {
    ModelFit part = fit;
    part.units.assign(fit.units.end() - count, fit.units.end());
    part.resident = std::accumulate(part.units.begin(), part.units.end(), std::uint64_t{0});
    return part;
}

/// Divides `params` over again from `need`, what a dry run of them measured,
/// and keeps that when it fits. Whether it was kept.
///
/// The first division is planned from the header, which knows the weights and
/// the cache and sets an allowance aside on every card for the rest -- 512 MiB
/// for buffers a dry run of flint put at 194 on a card without the output.
/// From the figures, the cards first in the order are packed closer to full.
/// It stands only when a dry run of it fits every card with the margins the
/// refusal keeps, so no card is handed more than it holds.
bool repacked(ModelParams& params, std::vector<CardNeed>& need, const std::vector<ComputeDevice>& cards,
              const GpuConfig& gpu) {
    if (need.empty() || params.n_gpu_layers >= 0 || !divided(params, gpu)) {
        return false;
    }
    const ModelFit fit = model_fit(params);
    if (fit.units.empty()) {
        return false;
    }
    const ModelFit measured = calibrated_fit(fit, llama_layer_assignment(params.tensor_split, fit.units.size()),
                                             need, runtime_allowance(cards));
    ModelParams again = planned_on(params, gpu, cards, &measured);
    if (again.tensor_split == params.tensor_split) {
        return false;
    }
    std::vector<CardNeed> checked = measured_need(again, cards);
    if (checked.empty() || !measured_shortfall(checked, cards, again).empty()) {
        return false;
    }
    params = std::move(again);
    need   = std::move(checked);
    return true;
}

/// Whether `params` fit `cards`, divided as they say or packed closer, as
/// they then say. `need` is left with the dry run's figures, when one was
/// asked.
bool holds(const std::vector<ComputeDevice>& cards, ModelParams& params, const GpuConfig& gpu,
           std::vector<CardNeed>& need) {
    return shortfall(cards, params, 0, {}, &need).empty() || repacked(params, need, cards, gpu);
}

/// How a load fits: not at all, with the whole cache, or with the window
/// cache only. See ModelParams::window_cache.
enum class Fit { No, Whole, Window };

/// How a load of `asked` fits `cards`, decided the way ModelHost::load
/// decides it: the whole cache before the window one. `place` divides a model
/// over them.
Fit fits_on(const std::vector<ComputeDevice>& cards, const ModelParams& asked, const GpuConfig& gpu,
            const std::function<ModelParams(const ModelParams&)>& place) {
    ModelParams           whole = place(asked);
    std::vector<CardNeed> need;
    if (holds(cards, whole, gpu, need)) {
        return Fit::Whole;
    }
    if (!window_could_help(whole, cards)) {
        return Fit::No;
    }
    ModelParams windowed  = asked;
    windowed.window_cache = true;
    windowed              = place(windowed);
    need.clear();
    return holds(cards, windowed, gpu, need) ? Fit::Window : Fit::No;
}

/// The same, divided as `gpu` divides it.
Fit fits_on(const std::vector<ComputeDevice>& cards, const ModelParams& asked, const GpuConfig& gpu) {
    return fits_on(cards, asked, gpu, [&](const ModelParams& params) { return planned_on(params, gpu, cards); });
}

/// `cards` with the room the delegator `placed` takes set aside, from a dry
/// run of it.
std::vector<ComputeDevice> less_delegator(std::vector<ComputeDevice> cards, const ModelParams& placed) {
    const std::vector<CardNeed> need = measured_need(placed, cards);
    for (ComputeDevice& card : cards) {
        const auto index = static_cast<std::size_t>(card.index);
        if (index < need.size() && need[index].total() > 0) {
            const std::uint64_t set_aside = need[index].total() + runtime_allowance(card);
            card.memory_free = card.memory_free > set_aside ? card.memory_free - set_aside : 0;
        }
    }
    return cards;
}

}  // namespace

std::vector<CardNeed> detail::dry_run(const ModelParams& params, const std::vector<ComputeDevice>& gpus) {
    return measured_need(params, gpus);
}

bool memory_has_room(std::uint64_t wanted, std::uint64_t resident, std::uint64_t going,
                     std::uint64_t used, std::uint64_t total) {
    const std::uint64_t available = total > used ? total - used : 0;
    const std::uint64_t headroom  = std::max<std::uint64_t>(2ULL << 30, total / 10);
    return wanted + headroom <= available + going && resident + wanted + headroom <= total;
}

int roomiest_context(int n_ctx, int most, std::uint32_t trained, const std::function<bool(int)>& fits) {
    if (trained > 0) {
        most = static_cast<int>(std::min<std::uint64_t>(static_cast<std::uint64_t>(std::max(0, most)), trained));
    }
    // The most first, then three quarters of it and a half, and so on down:
    // a few tries, each a header read and at most two dry runs, rather than
    // a search to the last token for a figure the next load moves anyway.
    // Whole kilotokens, which is how a context is written everywhere else.
    for (int top = most; top > n_ctx; top /= 2) {
        for (const int tried : {top, top / 4 * 3}) {
            const int rounded = tried / 1024 * 1024;
            if (rounded > n_ctx && fits(rounded)) {
                return rounded;
            }
        }
    }
    return n_ctx;
}

// ---------------------------------------------------------------------------
// ModelHost
// ---------------------------------------------------------------------------

ModelHost::ModelHost(std::filesystem::path log_path) {
    log::open(log_path);
    // Install the diversion before backend init so even startup chatter about
    // devices and backends goes to the file rather than to a terminal nobody has open.
    llama_log_set(log_to_file, nullptr);
    listen_for_aborts();

    // And stderr with it, which is not the same diversion and is the one that
    // matters when something goes badly wrong.
    //
    // llama_log_set catches everything ggml *reports*. It does not catch what
    // ggml does when it gives up: GGML_ABORT writes the file, the line and the
    // condition straight to stderr and calls abort(). In a window there is no
    // stderr to read, so a CUDA allocation failing halfway through a
    // thirty-gigabyte upload took the process with it and left a log that
    // simply stopped mid-sentence -- no error, no clue, nothing to act on. The
    // last thing written before the process died is exactly the thing worth
    // having.
    if (std::freopen(log_path.string().c_str(), "a", stderr) != nullptr) {
        std::setvbuf(stderr, nullptr, _IONBF, 0);   // unbuffered: it is a crash log
    }

    // Bring the loadable runtimes in before llama.cpp initializes, so the
    // devices they provide are there from the first model load. A fresh
    // install has none: Crucible ships no backends, and this does nothing until
    // one has been installed -- by the installer, by the window's setup when it
    // starts, or from the settings screen.
    RuntimeRegistry::load_all();

    RuntimeRegistry::init_llama();

    // The start of a runtime fetched for this Crucible went well: its
    // backends are in, and ggml has listed the cards.
    trial::started();
}

ModelHost::~ModelHost() {
    experts_.clear();
    router_.reset();
    llama_backend_free();
    log::close();
}

std::uint64_t ModelHost::resident_bytes() const {
    std::uint64_t total = 0;
    if (router_) {
        total += router_->bytes();
    }
    for (const Resident& resident : experts_) {
        total += resident.model->bytes();
    }
    return total;
}

std::vector<ModelHost::Held> ModelHost::held() const {
    std::vector<Held> out;
    out.reserve(experts_.size());
    for (const Resident& resident : experts_) {
        out.push_back({resident.id, resident.model.get()});
    }
    return out;
}

std::optional<ExpertId> ModelHost::loaded_expert() const {
    if (experts_.empty()) {
        return std::nullopt;
    }
    return experts_.back().id;
}

std::uint64_t ModelHost::estimate_bytes(const ModelParams& params) {
    std::error_code ec;
    const std::filesystem::path path(params.path);
    if (std::filesystem::is_directory(path, ec)) {
        // An MLX model: its weights are the files in the folder, and what it
        // holds once loaded is about their size and a tenth for the cache.
        std::uint64_t total = 0;
        for (const auto& entry : std::filesystem::directory_iterator(path, ec)) {
            if (entry.is_regular_file(ec)) {
                total += entry.file_size(ec);
            }
        }
        return total + total / 10;
    }
    const ModelShape shape = read_model_shape(path);
    if (shape.known) {
        return shape.resident_bytes(params.n_ctx);
    }
    const std::uintmax_t size = std::filesystem::file_size(path, ec);
    return ec ? 0 : static_cast<std::uint64_t>(size) + static_cast<std::uint64_t>(size) / 10;
}

bool ModelHost::fits_beside(const ModelParams& requested, bool beside_served) const {
    return fits_beside(requested, Role::Expert, beside_served);
}

bool ModelHost::fits_beside(const ModelParams& requested, Role role, bool beside_served) const {
    if (experts_.empty() && !router_ && !beside_served) {
        return true;   // nothing to share with; the load's own checks speak
    }
    // The cards, where they say what is free. That figure is live, so what is
    // already resident is in it.
    const std::vector<ComputeDevice> gpus = gpu_devices();
    const bool cards_say = std::any_of(gpus.begin(), gpus.end(),
                                       [](const ComputeDevice& gpu) { return gpu.memory_free > 0; });
    const auto place = [this, role](const ModelParams& params) { return placed(params, role); };
    if (cards_say && fits_on(gpus, requested, gpu_, place) == Fit::No) {
        return false;
    }

    // The machine's memory, where the cards share it or do not say. A model
    // that would leave less than a tenth of it -- and never under two
    // gigabytes -- is not loaded beside another: the desktop and everything
    // else on it live there too, and a machine paging its model weights is
    // slower than one that waited for the other model to finish.
    return !in_system_memory(gpus) || memory_holds(requested);
}

bool ModelHost::in_system_memory(const std::vector<ComputeDevice>& gpus) {
#if defined(__APPLE__)
    (void)gpus;
    return true;
#else
    return std::none_of(gpus.begin(), gpus.end(), [](const ComputeDevice& gpu) { return gpu.memory_total > 0; });
#endif
}

bool ModelHost::memory_holds(const ModelParams& params, bool unused_go, const Keep& keep) const {
    std::uint64_t used  = 0;
    std::uint64_t total = 0;
    if (!util::system_memory(used, total) || total == 0) {
        return true;   // nothing to judge by: the load's own checks speak
    }
    const std::vector<ComputeDevice> gpus   = gpu_devices();
    const bool                       system = in_system_memory(gpus);
    // What a resident holds of this memory: all of it where models live
    // here, and what is not on its cards otherwise -- the layers on the
    // processor, and the input embedding, which llama.cpp keeps here always.
    const auto share_of = [system](const ModelParams& loaded, const LoadedModel& model) {
        const std::uint64_t all = estimate_bytes(loaded);
        if (system) {
            return all;
        }
        std::uint64_t carded = 0;
        for (const std::uint64_t bytes : model.on_cards()) {
            carded += bytes;
        }
        return all > carded ? all - carded : std::uint64_t{0};
    };
    std::uint64_t resident = 0;
    std::uint64_t going    = 0;   // what the experts let go would give back
    for (const Resident& expert : experts_) {
        const std::uint64_t bytes = share_of(expert.params, *expert.model);
        if (unused_go && !(keep && keep(expert.params.path))) {
            going += bytes;
        } else {
            resident += bytes;
        }
    }
    // The delegator, unless it is the model asked about: one on the processor
    // asked whether it may stay there is not counted twice.
    if (router_ && router_->path() != params.path) {
        resident += router_->path() == router_asked_.path ? share_of(router_asked_, *router_) : router_->bytes();
    }
    return memory_has_room(estimate_bytes(params), resident, going, used, total);
}

bool ModelHost::free_one(const Keep& keep) {
    for (auto it = experts_.begin(); it != experts_.end(); ++it) {
        if (keep && keep(it->params.path)) {
            continue;
        }
        experts_.erase(it);
        return true;
    }
    return false;
}

std::vector<std::string> ModelHost::devices() {
    std::vector<std::string> names;
    for (ggml_backend_dev_t device : RuntimeRegistry::devices()) {
        if (device == nullptr) {
            continue;
        }
        const char* description = ggml_backend_dev_description(device);
        names.emplace_back(description != nullptr ? description : "unknown device");
    }
    return names;
}

ModelParams ModelHost::placed_delegator(const ModelParams& requested) const {
    ModelParams params = requested;
    params.sequences   = 1 + scoring_branches(requested);
    const ModelParams asked = params;
    place_delegator(params, gpu_);
    const std::vector<int> cards = delegator_cards(gpu_, asked);
    if (cards.empty() || shortfall(gpu_devices(), params).empty()) {
        return params;  // the mode leaves it alone, or the card it was given holds it
    }
    // The card place_delegator chose is too small for this delegator. Another
    // one may not be: the first that holds it gets it whole.
    for (const int card : cards) {
        ModelParams there = asked;
        pin_to_card(there, card);
        if (shortfall(gpu_devices(), there).empty()) {
            return there;
        }
    }
    // No one card holds it, so it is divided the way an expert would be --
    // which in "one card only" leaves it where it was, and the refusal stands.
    ModelParams divided = asked;
    if (refresh_gpu_split(divided, gpu_).empty()) {
        return params;
    }
    return divided;
}

std::unique_ptr<LoadedModel> ModelHost::load(const ModelParams& requested,
                                             Role role,
                                             const ProgressCallback& progress,
                                             const CancelCallback& cancel,
                                             std::string& error) {
    if (requested.path.empty()) {
        error = "no model file configured";
        return nullptr;
    }
    if (!std::filesystem::exists(requested.path)) {
        error = "model file not found: " + requested.path;
        return nullptr;
    }
    // From here to the end, ggml's device lists stay as they are: the split is
    // planned on them, and llama.cpp walks them in each dry run, the load, the
    // context and the projector. A runtime installed meanwhile waits for the
    // load to be over, and a load waits for one being registered.
    const RuntimeRegistry::Reading reading;

    // Ask before llama.cpp does. With no backend registered it throws "no CPU
    // backend found" from somewhere deep in the loader, which is a true
    // statement about ggml and a useless one about what to do next.
    if (RuntimeRegistry::devices().empty()) {
        error = "no runtime installed: install one in Settings, Runtimes";
        return nullptr;
    }
    const auto began = std::chrono::steady_clock::now();

    // Re-plan the split against the memory that is free at this instant.
    //
    // The one stamped on the config was worked out at startup, before the
    // delegator was loaded and before the desktop had done whatever it has
    // since done with the display card. Handing llama.cpp a plan for memory
    // that is no longer there is not a near miss: the load runs to the very
    // last allocation with 32 GB already uploaded and then fails on 48 MB of
    // KV cache. See refresh_gpu_split.
    ModelParams asked = requested;
    if (role == Role::Delegator) {
        asked.sequences = 1 + scoring_branches(asked);
    } else {
        asked = with_room(asked);
    }
    // A model bound for the processor has no cards to plan for: every check
    // below that asks them is passed over with an empty list.
    ModelParams params = asked.on_processor ? asked : placed(asked, role);
    const std::vector<ComputeDevice> cards = asked.on_processor ? std::vector<ComputeDevice>{} : gpu_devices();

    // What llama.cpp says `params` puts on each card, once a dry run of it has
    // been made: where the header leaves something open. See shortfall.
    std::vector<CardNeed> need;

    // The cache. llama.cpp keeps the whole context on every layer, sliding-
    // window ones included, because a cache keeping only the window cannot be
    // rewound past it, and reuse_prefix rewinds it every turn. So the whole
    // cache it is, unless that does not fit and the model has a window: then
    // the window cache, 2 GB less on flint at 32K, which reuse_prefix rewinds
    // only as far as it can.
    if (window_could_help(params, cards) && !holds(cards, params, gpu_, need)) {
        ModelParams windowed = asked;
        windowed.window_cache = true;
        params = placed(windowed, role);
        need.clear();
        note(std::filesystem::path(params.path).filename().string() + ": the whole cache does not fit at "
             + std::to_string(params.n_ctx) + " tokens, so the sliding-window layers keep their window only");
    }

    // Layers left to the program, and the processor allowed some: when the
    // whole model does not fit the cards, as many layers as a dry run says
    // fit go on them and the rest on the processor. Without this every layer
    // was asked for, and a model a little larger than the card did not load
    // at all, though Models had said it would run partly on the processor.
    // A layer count at a time, halving.
    if (!params.gpu_only && params.n_gpu_layers < 0 && !cards.empty()) {
        if (need.empty()) {
            need = measured_need(params, cards);
        }
        const int layers = static_cast<int>(read_model_shape(params.path).layers);
        if (layers > 0 && !need.empty() && !measured_shortfall(need, cards, params).empty()) {
            // Each count tried is divided over the cards afresh, as the
            // layers it puts there and no others: llama.cpp gives the cards
            // the last of them, and shares those out by the split. The split
            // planned for every layer, cut short, filled the card that ran
            // out first and left the rest part empty -- 2.5 GB of a 16 GB
            // card unused under flint, with six layers on the processor.
            const ModelFit whole    = model_fit(params);
            const bool     planning = divided(params, gpu_) && whole.units.size() == static_cast<std::size_t>(layers) + 1;
            const bool     desktop  = std::any_of(cards.begin(), cards.end(),
                                                  [](const ComputeDevice& card) { return card.display; });
            // `fits` holds on the cards and `over` does not; one past the
            // repeating layers is the output layer, which the whole asked for.
            int fits = 0;
            int over = layers + 1;
            std::vector<CardNeed> best;
            ModelParams           chosen = params;
            // One count tried. It is planned from `from` where the plan is
            // Crucible's, held to the margins by a dry run, and kept when it
            // fits. A plan that kept the desktop's room and does not fit is
            // tried again without it, since the room is kept only when the
            // layers fit beside it, and that is the dry run's to say.
            const auto take = [&](int count, const ModelFit& from) {
                ModelParams trial  = params;
                trial.n_gpu_layers = count;
                const ModelFit part = planning ? last_units(from, count) : ModelFit{};
                if (planning) {
                    trial = planned_on(trial, gpu_, cards, &part);
                }
                std::vector<CardNeed> got = measured_need(trial, cards);
                bool held = !got.empty() && measured_shortfall(got, cards, trial).empty();
                if (!held && planning && desktop) {
                    ModelParams bare = planned_on(trial, gpu_, without_room(cards), &part);
                    if (bare.tensor_split != trial.tensor_split) {
                        got   = measured_need(bare, cards);
                        held  = !got.empty() && measured_shortfall(got, cards, bare).empty();
                        trial = std::move(bare);
                    }
                }
                if (held) {
                    fits   = count;
                    best   = std::move(got);
                    chosen = std::move(trial);
                }
                return held;
            };
            while (over - fits > 1) {
                const int count = (fits + over) / 2;
                if (!take(count, whole)) {
                    over = count;
                }
            }
            // The header sets 512 MiB aside on every card for its buffers,
            // and a dry run of flint partly on the processor measured 345 on
            // the first card, 84 on the next and 306 on the last, the
            // output's. Planned from what the dry run of the count found
            // measured, each card's own buffers and the dry run's own
            // margins, a layer more can fit, 45 of flint's 49 on three cards
            // rather than 44. The count found is planned so first, which
            // keeps the desktop's room where the header's figures gave it up
            // and the layers fit beside it. Then a count more is tried at a
            // time, each a dry run held to the margins, from what the last
            // one that fitted measured.
            const auto measured = [&] {
                const auto on = static_cast<std::size_t>(fits);
                return calibrated_fit(whole, llama_layer_assignment(chosen.tensor_split, on), best,
                                      runtime_allowance(cards), whole.units.size() - on);
            };
            if (planning && fits > 0) {
                take(fits, measured());
                while (fits <= layers && take(fits + 1, measured())) {
                }
            }
            params              = fits > 0 ? chosen : params;
            params.n_gpu_layers = fits;
            need                = std::move(best);
            const std::string file = std::filesystem::path(params.path).filename().string();
            note(fits > layers ? file + ": all " + std::to_string(layers) + " layers on the cards, planned from a dry run"
                               : file + ": " + std::to_string(fits) + " of " + std::to_string(layers)
                                     + " layers on the cards, the rest on the processor");
        }
    }

    // Packed to llama.cpp's own figures: see repacked. A model only partly on
    // the cards was planned from a dry run as its layers were counted, above.
    if (params.n_gpu_layers < 0 && divided(params, gpu_)) {
        if (need.empty()) {
            need = measured_need(params, cards);
        }
        repacked(params, need, cards, gpu_);
    }

    // Refuse before allocating anything, which is the only point at which
    // saying no is cheap. Asked to, for any card: most drivers handed more
    // than theirs holds do not fail, they spill into system RAM and run on at
    // a crawl. And always for one that refuses: there it is the load that
    // fails, minutes in, or, with everything of the model's on the card and
    // no room for what the card computes in, the first answer, which took the
    // program with it.
    if (!params.on_processor) {
        // What is already on the cards, and what it is. Loading an expert
        // frees every expert nobody is using first, so what is resident then
        // is the delegator and the experts in use -- and loading the delegator
        // after a settings change is the mirror image of that.
        const std::uint64_t held = resident_bytes();
        const std::string   holder =
            role == Role::Expert ? (experts_.empty() ? "the delegator" : "the models in use")
                                 : "the resident experts";
        std::vector<ComputeDevice> strict;
        std::copy_if(cards.begin(), cards.end(), std::back_inserter(strict), refuses_when_full);
        std::string reason;
        if (params.vram_only || !strict.empty()) {
            reason = shortfall(cards, params, held, holder, &need);
        }
        if (!reason.empty() && !params.vram_only) {
            // With the least a card has been seen to need beside the buffers,
            // and no margin: nobody asked for one, and a no to a model that
            // would have run is worse than a load that fails.
            reason = measured_shortfall(need, strict, params, held, holder,
                                        [](const ComputeDevice&) { return std::uint64_t{128} << 20; });
        }
        if (!reason.empty()) {
            error = std::filesystem::path(params.path).filename().string() + " " + reason;
            return nullptr;
        }
    }

    ProgressBridge bridge{&progress, &cancel, -1.0F, false};

    // Divided over the cards as they were when it was judged: see shares_on.
    const std::vector<ComputeDevice> gpus = params.on_processor ? gpu_devices() : cards;
    LoadParams          load_params  = load_params_for(params, gpus);
    llama_model_params& model_params = load_params.model;
    model_params.progress_callback = progress_trampoline;
    model_params.progress_callback_user_data = &bridge;

    // Direct I/O reads the file straight to the device instead of through the
    // operating system's page cache -- which would otherwise hold a second,
    // full-size copy of every model in RAM long after it was uploaded -- and
    // reads it faster when it is not cached already. A model on the
    // processor is mapped, and works from the page cache's copy.
    const double   cached    = cached_share(params.path);
    const FileRead file_read = reading_for(params, gpus, cached);
    if (file_read == FileRead::Direct) {
        model_params.load_mode = LLAMA_LOAD_MODE_DIRECT_IO;
    }
    std::optional<weights::Loader> own;
    if (file_read == FileRead::Own) {
        model_params.load_mode = LLAMA_LOAD_MODE_NONE;
        own.emplace(params.path, cached >= 0.5,
                    [&bridge](float done) { progress_trampoline(done, &bridge); },
                    [&cancel] { return cancel && cancel(); });
    }
    // A file to be mapped that is not cached is read in ahead of the
    // mapping, by several readers at once. Gone, and its readers stopped,
    // once the load returns.
    std::optional<Prefetch> prefetch;
    if (file_read == FileRead::Prefetched) {
        prefetch.emplace(params.path);
    }

    // Layers left on the processor go in memory a card reads for itself, and
    // that comes in pieces, so that the window goes on drawing.
    std::optional<weights::PinnedInPieces> pieces;
    if (!gpus.empty() && model_params.n_gpu_layers != 0 && !model_params.no_host) {
        pieces.emplace();
    }

    const auto loading = std::chrono::steady_clock::now();
    reported_errors().clear();
    // Until its context is made and its projector read: see runtime/trial.hpp.
    const trial::Step step("loading " + std::filesystem::path(params.path).filename().string());
    llama_model* model = llama_model_load_from_file(params.path.c_str(), model_params);
    prefetch.reset();
    std::string sent = own ? own->said() : std::string();
    if (model == nullptr && own && own->used()) {
        bridge.canceled = bridge.canceled || (cancel && cancel());
        if (!bridge.canceled && !own->error().empty()) {
            // What went wrong here need not go wrong in llama.cpp's own way of
            // it, and when it does that is what is said.
            note(std::filesystem::path(params.path).filename().string() + ": " + own->error()
                 + ", so llama.cpp loads it its own way");
            own.reset();
            sent.clear();
            model_params.load_mode = llama_model_default_params().load_mode;
            reported_errors().clear();
            model = llama_model_load_from_file(params.path.c_str(), model_params);
        }
    }
    own.reset();
    pieces.reset();
    if (model == nullptr) {
        // Stopped on purpose is not a failure, and must not be reported as one:
        // "could not load, turn off GPU-only compute" is bad advice to give
        // somebody who pressed stop.
        if (bridge.canceled) {
            error = "stopped";
            return nullptr;
        }
        const std::string said = load_failure();
        const std::string file = std::filesystem::path(params.path).filename().string();
        // A model newer than this llama.cpp is not one that is too large,
        // whatever the settings: saying so sent somebody looking at memory.
        static const std::regex unknown(R"(unknown model architecture: '([^']+)')");
        std::smatch kind;
        if (std::regex_search(said, kind, unknown)) {
            error = file + " is a " + kind[1].str() + " model, which this Crucible's llama.cpp cannot run yet";
            return nullptr;
        }
        error = "llama.cpp could not load " + file + (said.empty() ? std::string() : ": " + said)
              + " (see the Crucible log)";
        // With every layer pinned to the GPU there is no partial offload to
        // fall back on, so a model that no longer fits fails outright rather
        // than quietly running part of itself on the processor -- which is
        // the whole point of the setting, but is worth saying when memory is
        // what llama.cpp ran out of.
        const bool memory = said.empty() || said.find("alloc") != std::string::npos
                         || said.find("memory") != std::string::npos;
        if (params.gpu_only && memory) {
            error += ". Too large for the cards? Turn off \"Keep every layer on the GPU\"";
        }
        return nullptr;
    }

    // A file with no vocabulary -- converted without one, for a program that
    // tokenizes on its own -- loads, and then the first text asked of it ends
    // the program: llama.cpp aborts rather than tokenize with nothing
    // (llama-vocab.cpp, tokenize). Nothing here can talk to one.
    if (llama_vocab_type(llama_model_get_vocab(model)) == LLAMA_VOCAB_TYPE_NONE) {
        llama_model_free(model);
        error = std::filesystem::path(params.path).filename().string()
              + " has no vocabulary, so it cannot read or write text";
        return nullptr;
    }

    const auto weighed = std::chrono::steady_clock::now();
    llama_context* ctx = context_for(model, params);
    // A context grown past the seat's own for a turn's work is a ceiling, not
    // a demand (see with_room): when the cards do not hold it after all, the
    // seat's own is tried on the weights already loaded before giving up.
    if (ctx == nullptr && requested.n_ctx > 0 && params.n_ctx > requested.n_ctx) {
        note(std::filesystem::path(params.path).filename().string() + ": a context of "
             + std::to_string(params.n_ctx) + " tokens did not fit after all, so "
             + std::to_string(requested.n_ctx) + " as the seat asks");
        params.n_ctx        = requested.n_ctx;
        params.window_cache = requested.window_cache;
        ctx = context_for(model, params);
    }
    if (ctx == nullptr) {
        llama_model_free(model);
        error = "could not create a context for " + params.path
              + " (n_ctx " + std::to_string(params.n_ctx) + " may not fit)";
        return nullptr;
    }
    const auto contexted = std::chrono::steady_clock::now();

    std::unique_ptr<LoadedModel> loaded(new LoadedModel(model, ctx, params.path));
    loaded->window_cache_      = params.window_cache;
    loaded->part_on_processor_ = params.on_processor
                              || (params.n_gpu_layers >= 0
                                  && params.n_gpu_layers <= static_cast<int>(read_model_shape(params.path).layers));
    for (const CardNeed& card : cards_of(ctx)) {
        loaded->on_cards_.push_back(card.total());
    }
    if (role == Role::Delegator) {
        router_loaded_ = params;
        // What routing kept the last time this delegator was loaded this way.
        router_key_ = context_key(params);
        if (kept_key_ == router_key_) {
            loaded->kept_ = std::move(kept_routing_);
        }
        kept_routing_.clear();
        kept_key_.clear();
    }
#if defined(CRUCIBLE_HAS_MTMD)
    // A vision model's projector, when there is one beside it: what lets it
    // read the pictures it is sent. A projector that will not load leaves a
    // model that reads text, which is what it was before anyone looked.
    if (role == Role::Expert) {
        if (const std::filesystem::path projector = find_projector(params.path); !projector.empty()) {
            mtmd_context_params vision = mtmd_context_params_default();
            vision.n_threads     = resolve_threads(params.n_threads);
            vision.print_timings = false;
            const ProjectorDryRun processor = dry_run(projector, vision, nullptr);
            // Some models read a picture with attention both ways, Gemma 3
            // and 4 among them, and have to read it in one micro-batch. A
            // larger batch read that way ends the program (llama-context.cpp,
            // decode), and a picture read in two is two halves that never saw
            // each other. So a projector that takes pictures of any size is
            // held to what one micro-batch reads, as llama-server holds it.
            // One of a fixed size fits or is refused (chat_with_pictures).
            const int micro = static_cast<int>(llama_n_ubatch(ctx));
            if (processor.whole && processor.most_tokens > micro) {
                vision.image_max_tokens = micro;
                note(std::filesystem::path(params.path).filename().string() + ": pictures held to "
                     + std::to_string(micro) + " tokens, what it reads in one micro-batch");
            }
            vision.use_gpu = params.n_gpu_layers != 0;
            if (vision.use_gpu) {
                vision.device  = projector_card(projector, vision, processor);
                vision.use_gpu = vision.device != nullptr;
                if (!vision.use_gpu) {
                    note(std::filesystem::path(params.path).filename().string()
                         + ": no card has room for its projector, so pictures are read on the processor");
                }
            }
            loaded->vision_ = mtmd_init_from_file(projector.string().c_str(), model, vision);
            if (loaded->vision_ != nullptr) {
                loaded->projector_ = projector.string();
            }
        }
    }
#endif
    // Where the time went, for anyone asking why a load was slow: planning
    // is the header reads and dry runs, the weights are the disk and the
    // links to the cards.
    const auto ms = [](std::chrono::steady_clock::time_point from, std::chrono::steady_clock::time_point to) {
        return std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(to - from).count());
    };
    const auto done = std::chrono::steady_clock::now();
    const std::string how = !sent.empty()                       ? sent
                          : file_read == FileRead::Direct     ? "read directly"
                          : file_read == FileRead::Prefetched ? "mapped, read ahead"
                                                              : "mapped";
    note(std::filesystem::path(params.path).filename().string() + ": planned in " + ms(began, loading)
         + " ms, weights in " + ms(loading, weighed) + " ms (" + how + "), context in "
         + ms(weighed, contexted) + " ms, projector in " + ms(contexted, done) + " ms");
    // Reading the file's header and its words takes a hundred megabytes that
    // are free again by now.
    util::give_back_memory();
    return loaded;
}

LoadedModel* ModelHost::acquire_router(const ModelParams& params,
                                       const ProgressCallback& progress,
                                       const CancelCallback& cancel,
                                       std::string& error,
                                       const Keep& keep,
                                       bool* crowded,
                                       bool beside_served,
                                       const std::function<void()>& idle_served) {
    if (crowded != nullptr) {
        *crowded = false;
    }
    // Kept for an expert's context to leave it room: see with_room.
    router_asked_ = params;
    if (router_ && !router_->failed().empty()) {
        router_.reset();   // a card gave up on it: read again, if there is room
    }
    if (router_ && router_->path() == params.path) {
        return router_.get();
    }

    // Make room, if the delegator needs it.
    //
    // Reached with "keep delegator loaded" off, where the expert of the last
    // prompt is still resident when the delegator comes back for the next
    // one. Asking first rather than loading and hoping matters because a
    // driver handed more than the card holds does not fail -- it spills into
    // system RAM, and a delegator running from there takes seconds per
    // decision with nothing on screen to say why.
    //
    // On the processor, when the cards have no room beside the experts, the
    // settings and the machine's memory allow it, and the expert it would
    // push out is slow to load again: a delegator there routes in a few
    // seconds, and that expert is the one the next prompt is most likely for
    // -- thirty seconds and more to load back for a 30 GB model on cards
    // wired for one lane. One that comes back in a second is let go instead.
    // And when every expert there is in use, routing from the processor
    // beats routing on keywords.
    //
    // Otherwise only experts nobody is using are freed for it, the least
    // recently used first. When the ones in use leave no room, the delegator
    // waits: routing goes on keywords meanwhile, which is a worse pick, where
    // the alternative is a crash mid-answer.
    //
    // Nor is a model on another runtime let go for it where the processor
    // will do: that one may take a minute to start again.
    if (routes_off_cards(params, keep, beside_served || idle_served)) {
        ModelParams off_cards  = params;
        off_cards.on_processor = true;
        note(std::filesystem::path(params.path).filename().string()
             + ": no room on the cards beside the experts, so the delegator runs on the processor");
        router_              = load(off_cards, Role::Delegator, progress, cancel, error);
        router_on_processor_ = router_ != nullptr;
        return router_.get();
    }
    // Where models live in the machine's memory, that is where the room is
    // made: on a Mac, as well as on its GPU's share of the memory.
    //
    // One on another runtime that nobody is using goes the same way, after
    // those experts, while the delegator still has no room. Its process is
    // out of this host's sight but not out of the memory figures asked here,
    // and on a Mac it shares the one memory with the delegator.
    const ModelParams planned = placed_delegator(params);
    const bool        system  = in_system_memory(gpu_devices());
    const auto        no_room = [&] {
        return !shortfall(gpu_devices(), planned).empty() || (system && !memory_holds(params));
    };
    std::function<void()> unused_served = idle_served;
    while ((!experts_.empty() || unused_served) && no_room()) {
        if (free_one(keep)) {
            continue;
        }
        if (unused_served) {
            unused_served();
            unused_served = nullptr;
            continue;
        }
        if (crowded != nullptr) {
            *crowded = true;
        }
        error = "the experts in use leave no room for the delegator";
        return nullptr;
    }

    // One in use on another runtime is in a process of its own, where this
    // host can neither see nor free it. The delegator is loaded beside it when both
    // fit, asked the way an expert's load asks, and otherwise not at all:
    // crowded out as it is by experts in use, until that model is let go.
    if (beside_served && !fits_beside(params, Role::Delegator, beside_served)) {
        if (crowded != nullptr) {
            *crowded = true;
        }
        error = "the models in use leave no room for the delegator";
        return nullptr;
    }

    router_              = load(params, Role::Delegator, progress, cancel, error);
    router_on_processor_ = false;
    return router_.get();
}

void ModelHost::release_router() {
    if (router_) {
        kept_key_     = router_key_;
        kept_routing_ = std::move(router_->kept_);
    }
    router_.reset();
    router_on_processor_ = false;
}

LoadedModel* ModelHost::router_for_serving(int n_ctx) {
    if (!router_) {
        return nullptr;
    }
    LoadedModel& router = *router_;
    if (router.serving_ && !router.serving_->failed().empty()) {
        release_router_serving();
    }
    if (n_ctx <= router.context_size()) {
        return &router;
    }
    if (router.serving_asked_ == n_ctx) {
        return router.serving_ ? router.serving_.get() : &router;
    }
    release_router_serving();
    router.serving_asked_ = n_ctx;

    // The cache follows the layers, so each card the delegator is on is
    // asked for its share of a longer one, beside the compute buffers a
    // context of its own has, and the headroom every load leaves. One on the
    // processor asks the machine's memory instead.
    const ModelParams&               loaded = router_loaded_;
    const ModelShape                 shape  = read_model_shape(loaded.path);
    const std::vector<ComputeDevice> cards  = loaded.on_processor ? std::vector<ComputeDevice>{} : gpu_devices();
    std::uint64_t                    held   = 0;
    for (const ComputeDevice& card : cards) {
        if (static_cast<std::size_t>(card.index) < router.on_cards_.size()) {
            held += router.on_cards_[static_cast<std::size_t>(card.index)];
        }
    }
    const int copies = input_copies(static_cast<std::size_t>(std::count_if(router.on_cards_.begin(), router.on_cards_.end(),
                                                                          [](std::uint64_t bytes) { return bytes > 0; })),
                                    true);
    const auto fits = [&](int tokens) {
        if (!shape.known) {
            return true;   // nothing to judge by: the context's own allocation says
        }
        const std::uint64_t sliding = shape.sliding_cells(tokens, loaded.n_batch, loaded.window_cache);
        const std::uint64_t cache   = shape.kv_bytes(tokens, sliding) + shape.state_bytes();
        const std::uint64_t compute = shape.working_bytes(tokens, loaded.n_batch, sliding, loaded.flash_attn, copies)
                                    + shape.logit_bytes(1);
        if (held == 0) {
            std::uint64_t used  = 0;
            std::uint64_t total = 0;
            return !util::system_memory(used, total) || memory_has_room(cache + compute, 0, 0, used, total);
        }
        for (const ComputeDevice& card : cards) {
            const auto          index = static_cast<std::size_t>(card.index);
            const std::uint64_t here  = index < router.on_cards_.size() ? router.on_cards_[index] : 0;
            if (here == 0) {
                continue;
            }
            const auto share = static_cast<std::uint64_t>(static_cast<double>(cache) * static_cast<double>(here)
                                                          / static_cast<double>(held));
            if (share + compute + kCardHeadroom > card.memory_free) {
                return false;
            }
        }
        return true;
    };
    const int chosen = roomiest_context(router.context_size(), n_ctx, shape.trained, fits);
    if (chosen <= router.context_size()) {
        return &router;
    }
    ModelParams params = loaded;
    params.n_ctx       = chosen;
    params.sequences   = 1;
    params.own_caches  = false;
    llama_context* ctx = context_for(router.model_, params);
    if (ctx == nullptr) {
        return &router;
    }
    router.serving_.reset(new LoadedModel(router.model_, ctx, router.path_));
    LoadedModel& serving       = *router.serving_;
    serving.owns_model_        = false;
    serving.window_cache_      = params.window_cache;
    serving.part_on_processor_ = router.part_on_processor_;
    // What it holds is the delegator's to give back when it goes, which is
    // what freeing the delegator for an expert's room is planned on.
    const std::vector<CardNeed> holds = cards_of(ctx);
    serving.on_cards_.resize(holds.size());
    router.on_cards_.resize(std::max(router.on_cards_.size(), holds.size()));
    for (std::size_t i = 0; i < holds.size(); ++i) {
        serving.on_cards_[i] = holds[i].cache + holds[i].compute;
        router.on_cards_[i] += serving.on_cards_[i];
    }
    note(std::filesystem::path(loaded.path).filename().string() + ": a context of " + std::to_string(chosen)
         + " tokens of its own for the API server, beside routing's " + std::to_string(router.context_size()));
    return &serving;
}

void ModelHost::release_router_serving() {
    if (!router_ || !router_->serving_) {
        return;
    }
    LoadedModel& router = *router_;
    for (std::size_t i = 0; i < router.serving_->on_cards_.size() && i < router.on_cards_.size(); ++i) {
        router.on_cards_[i] -= std::min(router.on_cards_[i], router.serving_->on_cards_[i]);
    }
    router.serving_.reset();
    router.serving_asked_ = 0;
}

bool ModelHost::processor_may_hold(const ModelParams& params) const {
    // Asked only of the delegator. "Keep every layer on the GPU" and "Use
    // dedicated VRAM only" are about the experts, and the delegator kept to
    // them cost the most: with the cards full, every message pushed the
    // expert out to route it and read it back, 7 s of delegator and 32 s of
    // Qwen on cards wired for one lane, for a one-line follow-up. Routing is
    // a few short reads, which the processor does in a second or two.
    if (params.remote() || params.path.empty()) {
        return false;
    }
    std::uint64_t used  = 0;
    std::uint64_t total = 0;
    return util::system_memory(used, total) && total > 0 && memory_holds(params);
}

bool ModelHost::router_could_move(const Keep& keep, bool beside_served) const {
    return router_ && router_on_processor_ && router_asked_.path == router_->path()
        && !routes_off_cards(router_asked_, keep, beside_served);
}

bool ModelHost::routes_off_cards(const ModelParams& params, const Keep& keep, bool beside_served) const {
    const std::vector<ComputeDevice> cards = gpu_devices();
    // Where the cards share the machine's memory, the processor's is the same
    // one, and nothing is gained by going there for want of room.
    const bool served = beside_served && !in_system_memory(cards);
    if ((experts_.empty() && !served) || !processor_may_hold(params)) {
        return false;
    }
    if (shortfall(cards, placed_delegator(params)).empty()) {
        return false;   // room on the cards beside the experts
    }
    if (served) {
        return true;
    }
    const bool all_in_use = std::all_of(experts_.begin(), experts_.end(), [&keep](const Resident& resident) {
        return keep && keep(resident.params.path);
    });
    // An expert partly on the processor is slow to lose however fast it
    // loads: the conversation its cache holds is read again at the
    // processor's pace. gpt-oss-20b half on one card came back from memory
    // in two seconds, and then took twenty to read the conversation.
    const LoadedModel& last = *experts_.back().model;
    return all_in_use || last.part_on_processor_ || reload_seconds(last) > kReloadWorthKeeping;
}

bool ModelHost::fits_now(const ModelParams& params) const {
    const std::vector<ComputeDevice> cards = gpu_devices();
    // Where models live in the machine's memory, that is the room asked of:
    // on a machine with no GPU, every expert asked for stayed beside the
    // next until the memory ran out.
    if (in_system_memory(cards) && !memory_holds(params)) {
        return false;
    }
    if (std::none_of(cards.begin(), cards.end(), [](const ComputeDevice& card) { return card.memory_total > 0; })) {
        return true;   // no cards to judge by
    }
    return fits_on(cards, params, gpu_) != Fit::No;
}

bool ModelHost::needs_router_room(const ModelParams& params, const Keep& keep) const {
    if (!router_ || router_on_processor_) {
        return false;   // nothing of the delegator's on the cards
    }
    std::error_code ec;
    if (params.remote() || params.path.empty()) {
        return false;
    }
    if (std::filesystem::is_directory(params.path, ec)) {
        return true;    // on another runtime, in a process of its own: not this host's to judge
    }
    for (const Resident& resident : experts_) {
        if (resident.params.path == params.path) {
            return false;   // already here, or loaded again beside itself as before
        }
    }
    std::vector<ComputeDevice> cards = gpu_devices();
    // Where models live in the machine's memory, the delegator stays when
    // the expert fits there beside it and the experts in use.
    if (in_system_memory(cards) && !memory_holds(params, true, keep)) {
        return true;
    }
    if (std::none_of(cards.begin(), cards.end(), [](const ComputeDevice& card) { return card.memory_total > 0; })) {
        return false;
    }
    // The cards as they would be with the experts nobody holds let go, as
    // acquire_expert lets them go when it needs their room.
    for (const Resident& resident : experts_) {
        if (keep && keep(resident.params.path)) {
            continue;
        }
        for (ComputeDevice& card : cards) {
            const auto index = static_cast<std::size_t>(card.index);
            if (index < resident.model->on_cards_.size()) {
                card.memory_free = std::min(card.memory_total, card.memory_free + resident.model->on_cards_[index]);
            }
        }
    }
    return fits_on(cards, params, gpu_) == Fit::No;
}

std::string ModelHost::context_key(const ModelParams& params) {
    // The file as it is on disk, so one replaced under the same name is not
    // taken for the one the prompts were evaluated with.
    std::error_code ec;
    const std::uintmax_t size    = std::filesystem::file_size(params.path, ec);
    const long long      written = static_cast<long long>(
        std::filesystem::last_write_time(params.path, ec).time_since_epoch().count());
    return params.path + '\n' + std::to_string(size) + '\n' + std::to_string(written) + '\n'
         + std::to_string(params.n_ctx) + '\n' + std::to_string(params.n_batch) + '\n'
         + std::to_string(params.sequences) + '\n' + (params.flash_attn ? "flash" : "plain")
         + (params.window_cache ? " window" : " whole");
}

ModelParams ModelHost::placed(const ModelParams& requested, Role role) const {
    if (role == Role::Delegator) {
        return placed_delegator(requested);
    }
    ModelParams params = requested;
    refresh_gpu_split(params, gpu_);
    return params;
}

ModelParams ModelHost::with_room(const ModelParams& asked) const {
    if (asked.n_ctx_most <= asked.n_ctx) {
        return asked;
    }
    // Only a model bound for the cards whole, on cards that say what they
    // have free. With layers left on the processor a longer cache is the
    // processor's memory and its time, which nobody asked to spend.
    const ModelShape shape = read_model_shape(asked.path);
    if (!shape.known || (asked.n_gpu_layers >= 0 && asked.n_gpu_layers < static_cast<int>(shape.layers))) {
        return asked;
    }
    std::vector<ComputeDevice> cards = gpu_devices();
    if (std::none_of(cards.begin(), cards.end(), [](const ComputeDevice& card) { return card.memory_total > 0; })) {
        return asked;
    }
    // The delegator is let go while an expert loads and comes back to route
    // the next step, which, with the turn still holding this model, it can
    // only do beside it. Its room is kept when it had room beside the context
    // asked for: the cache grows into memory nobody would have used, rather
    // than into the delegator's, which would send routing to keywords.
    if (!router_ && !router_asked_.path.empty()) {
        const std::vector<ComputeDevice> spared = less_delegator(cards, placed_delegator(router_asked_));
        if (fits_on(spared, asked, gpu_) != Fit::No) {
            cards = spared;
        }
    }
    ModelParams grown = asked;
    Fit         fit   = Fit::No;   // how the last context tried fits: the one chosen, when one is
    grown.n_ctx = roomiest_context(asked.n_ctx, asked.n_ctx_most, shape.trained, [&](int n_ctx) {
        ModelParams tried = asked;
        tried.n_ctx = n_ctx;
        fit = fits_on(cards, tried, gpu_);
        return fit != Fit::No;
    });
    if (grown.n_ctx == asked.n_ctx) {
        return asked;
    }
    // The window cache when that is what makes room for the context, or
    // the load, which knows nothing of the delegator's room, would take the
    // whole cache wherever the cards hold it.
    grown.window_cache = fit == Fit::Window;
    note(std::filesystem::path(asked.path).filename().string() + ": a context of " + std::to_string(grown.n_ctx)
         + " tokens rather than " + std::to_string(asked.n_ctx) + ", which the cards hold"
         + (grown.window_cache ? " with the sliding-window layers keeping their window only" : ""));
    return grown;
}

bool ModelHost::could_hold(const ModelParams& params, bool delegator_stays) const {
    std::error_code ec;
    if (params.remote() || params.path.empty() || std::filesystem::is_directory(params.path, ec)) {
        return true;   // nothing of this host's to load: a provider's model, or an MLX one
    }
    const ModelShape shape = read_model_shape(params.path);
    if (shape.weights == 0 || (params.n_gpu_layers >= 0 && params.n_gpu_layers < static_cast<int>(shape.layers))) {
        return true;   // no header to judge by, or set to run partly on the processor: the load says
    }
    std::vector<ComputeDevice> cards = gpu_devices();
    if (std::none_of(cards.begin(), cards.end(), [](const ComputeDevice& card) { return card.memory_total > 0; })) {
        return true;
    }
    // Crucible's own models are let go for one that needs the room -- the
    // ones in use when whoever holds them is done -- so what they hold
    // counts as free. The delegator does not when it stays loaded.
    const auto give_back = [&cards](const LoadedModel& model) {
        for (ComputeDevice& card : cards) {
            const auto index = static_cast<std::size_t>(card.index);
            if (index < model.on_cards_.size()) {
                card.memory_free = std::min(card.memory_total, card.memory_free + model.on_cards_[index]);
            }
        }
    };
    for (const Resident& resident : experts_) {
        give_back(*resident.model);
    }
    if (router_ && !delegator_stays) {
        give_back(*router_);
    }
    return fits_on(cards, params, gpu_) != Fit::No;
}

/// Would these two be the same loaded model?
///
/// Only the fields that are baked into the model and its context at load time.
/// Sampling is not among them -- temperature and the rest are handed to
/// generate() per call, so two seats that differ only in how they sample can
/// share one loaded model.
bool same_load(const ModelParams& a, const ModelParams& b) {
    return a.path         == b.path
        && a.n_ctx        == b.n_ctx
        && a.n_batch      == b.n_batch
        && a.n_gpu_layers == b.n_gpu_layers
        && a.main_gpu     == b.main_gpu
        && a.split_mode   == b.split_mode
        && a.flash_attn   == b.flash_attn
        && a.tensor_split == b.tensor_split
        && a.no_host      == b.no_host
        && a.sequences    == b.sequences
        && a.own_caches   == b.own_caches;
}

std::optional<std::size_t> ModelHost::reusable(const ExpertId& id, const ModelParams& params,
                                               const Keep& keep) const {
    // Already resident, under this seat or another. The same weights loaded
    // the same way are one model whichever seat names them: the seats are
    // Crucible's idea, not llama.cpp's, and reloading a file already in memory
    // cost half a minute on every route change for anyone who had not yet
    // found nine different models to fill the table with.
    for (std::size_t at = 0; at < experts_.size(); ++at) {
        const Resident& resident = experts_[at];
        // Except when it was loaded with less room than this load may take
        // and nobody is using it: a model loaded for a plain chat, wanted now
        // by a turn with the tools, is loaded again with the context the
        // cards hold for it.
        const bool roomier = params.n_ctx_most > resident.params.n_ctx_most
                          && !(keep && keep(resident.params.path));
        if (resident.params.path == params.path && (resident.id == id || same_load(resident.params, params))
            && !roomier && resident.model->failed().empty()) {
            return at;
        }
    }
    return std::nullopt;
}

bool ModelHost::resident_for(const ExpertId& id, const ModelParams& params, const Keep& keep) const {
    return reusable(id, params, keep).has_value();
}

LoadedModel* ModelHost::acquire_expert(const ExpertId& id,
                                       const ModelParams& params,
                                       const ProgressCallback& progress,
                                       const CancelCallback& cancel,
                                       std::string& error,
                                       const Keep& keep,
                                       bool* crowded,
                                       bool beside_served) {
    if (crowded != nullptr) {
        *crowded = false;
    }
    // Already resident, and moved to the back, as the one most recently
    // asked for. See reusable.
    if (const std::optional<std::size_t> at = reusable(id, params, keep)) {
        Resident resident = std::move(experts_[*at]);
        experts_.erase(experts_.begin() + static_cast<std::ptrdiff_t>(*at));
        resident.id = id;
        experts_.push_back(std::move(resident));
        return experts_.back().model.get();
    }

    // Free first, then load, and only as much as the new one needs: the
    // experts nobody is using go the least recently used first, until it
    // fits beside the rest. Freeing every one of them, as this did, meant a
    // question to one expert and back to another loaded both again, half a
    // minute each, on cards that had held the two side by side.
    //
    // A copy of the same file nobody is using goes before anything: loaded
    // with less room than this load may take, or another way, it would
    // otherwise stay beside the new one, two of the same weights resident.
    experts_.erase(std::remove_if(experts_.begin(), experts_.end(),
                                  [&params, &keep](const Resident& resident) {
                                      return resident.params.path == params.path
                                          && !(keep && keep(resident.params.path));
                                  }),
                   experts_.end());
    bool fits = true;
    while (!experts_.empty() && !(fits = fits_now(params)) && free_one(keep)) {
    }

    // What is left fits beside it, or is in use, and so is one on another
    // runtime the caller says is there. The new one is loaded beside them when there is room,
    // and otherwise not at all: the caller waits for a lease to end.
    if ((!experts_.empty() && !fits) || (beside_served && !fits_beside(params, beside_served))) {
        if (crowded != nullptr) {
            *crowded = true;
        }
        error = "the models in use leave no room for " + std::filesystem::path(params.path).filename().string();
        return nullptr;
    }

    std::unique_ptr<LoadedModel> model = load(params, Role::Expert, progress, cancel, error);
    if (!model) {
        return nullptr;
    }
    experts_.push_back(Resident{id, params, std::move(model)});
    return experts_.back().model.get();
}

void ModelHost::release_experts(const Keep& keep) {
    while (free_one(keep)) {
    }
}

}  // namespace crucible
