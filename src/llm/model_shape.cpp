// SPDX-License-Identifier: MIT
//
// Reading a GGUF header. See model_shape.hpp for why this is read and not
// estimated.
#include "crucible/llm/model_shape.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "crucible/llm/decode.hpp"
#include "crucible/util/gguf.hpp"

namespace crucible {
namespace {

/// Two bytes per element: llama.cpp's default KV cache is f16, and a quantised
/// cache would only ever be smaller. Erring large is the safe direction for
/// every caller here.
constexpr std::uint64_t kKvElementBytes = 2;

/// Four bytes per element of recurrent state: llama.cpp allocates both the
/// convolution window and the SSM state as f32.
constexpr std::uint64_t kStateElementBytes = 4;

/// What one card works in beyond the masks and the scores.
///
/// Two things, and the second is the larger. The rest of the compute buffer
/// llama.cpp reserves and reports is 130 MiB for a 48-block model with a
/// 2048-wide embedding at a batch of 512. What it does not report is what CUDA
/// itself takes once the graph runs -- cuBLAS workspaces, graph capture, the
/// driver's own bookkeeping -- which on the same model measured between 150
/// and 450 MB per card, most on the card doing the most work.
///
/// So this is 512 MiB: enough for both, on the evidence. It is the only
/// allowance in this file; everything else is read from the header.
constexpr std::uint64_t kActivationAllowance = 512ULL * 1024 * 1024;

/// One unsigned value, or the per-layer list of them.
///
/// Both spellings are in the wild for the same key: a plain model writes
/// `attention.head_count_kv` as a number, while a hybrid one -- LFM2, and
/// anything else that alternates attention with something cheaper -- writes an
/// array with a zero for every layer that has no KV cache at all.
std::vector<std::uint64_t> unsigned_values(const gguf::File& gguf, const std::string& key) {
    return gguf.unsigneds(key);
}

std::uint64_t first_or(const std::vector<std::uint64_t>& values, std::uint64_t fallback) {
    return values.empty() ? fallback : values.front();
}

/// Cells of cache for `tokens`: llama.cpp pads a cache to a multiple of 256.
std::uint64_t padded_cells(std::uint64_t tokens) {
    return (tokens + 255) / 256 * 256;
}

/// The most tokens a card computes at once: Batch, up to llama.cpp's 512. See
/// context_params_for in model_host.cpp.
std::uint64_t micro_batch(int n_batch) {
    return static_cast<std::uint64_t>(std::clamp(n_batch, 1, 512));
}

/// Which blocks attend through a sliding window, as llama.cpp decides it.
///
/// A file can say so outright: a flag per block, the way flint writes it, or
/// one number n for "the last of every n blocks sees everything and the rest
/// slide". Most files say nothing and leave llama.cpp to a default of its own
/// for the architecture; the ones here are the families that rely on that,
/// gpt-oss among them. Any other architecture is read as sliding nowhere,
/// which charges it the whole cache -- an overestimate, and the safe way to
/// be wrong, since a dry run measures the real figure before anything is
/// refused on it.
std::vector<bool> sliding_blocks(const gguf::File& gguf, const std::string& arch, std::size_t layers) {
    std::vector<bool> sliding(layers, false);
    const std::string  key    = arch + ".attention.sliding_window_pattern";
    const gguf::Value* stated = gguf.find(key);
    if (stated != nullptr && stated->type == gguf::Type::Array) {
        const std::size_t count = std::min<std::size_t>(stated->integers.size(), layers);
        for (std::size_t i = 0; i < count; ++i) {
            sliding[i] = stated->integers[i] != 0;
        }
        return sliding;
    }

    std::uint64_t every = 0;
    if (stated != nullptr) {
        const std::vector<std::uint64_t> values = unsigned_values(gguf, key);
        if (values.empty()) {
            return sliding;
        }
        every = values.front();
    } else {
        static constexpr std::pair<std::string_view, std::uint64_t> kDefaults[] = {
            {"gpt-oss", 2}, {"gemma2", 2}, {"gemma3", 6}, {"cohere2", 4},
        };
        const auto* found = std::find_if(std::begin(kDefaults), std::end(kDefaults),
                                         [&arch](const auto& entry) { return entry.first == arch; });
        if (found == std::end(kDefaults)) {
            return sliding;
        }
        every = found->second;
    }
    for (std::size_t i = 0; i < layers; ++i) {
        // llama_hparams::set_swa_pattern's rule, where zero means all of them.
        sliding[i] = every == 0 || i % every < every - 1;
    }
    return sliding;
}

/// The block a tensor belongs to, or -1 for one that belongs to none.
///
/// Every architecture names its repeating tensors `blk.<n>.<what>`, which is
/// the only naming convention this file relies on -- and the one llama.cpp
/// itself builds every model from, so a file that broke it would not load.
std::int64_t block_of(std::string_view name, std::string_view& suffix) {
    constexpr std::string_view kPrefix = "blk.";
    if (name.substr(0, kPrefix.size()) != kPrefix) {
        return -1;
    }
    const std::size_t dot = name.find('.', kPrefix.size());
    if (dot == std::string_view::npos) {
        return -1;
    }
    const std::string digits(name.substr(kPrefix.size(), dot - kPrefix.size()));
    if (digits.empty() ||
        !std::all_of(digits.begin(), digits.end(),
                     [](unsigned char c) { return std::isdigit(c) != 0; })) {
        return -1;
    }
    suffix = name.substr(dot + 1);
    return std::strtoll(digits.c_str(), nullptr, 10);
}

/// The tables a model looks its input up in, all of which llama.cpp keeps in
/// system memory: the ones it lists as LLM_TENSOR_LAYER_INPUT.
bool is_input_table(std::string_view name) {
    return name == "token_embd.weight" || name == "position_embd.weight" || name == "token_types.weight"
        || name == "per_layer_token_embd.weight";
}

/// Whether a block's tensor is one of the projections it attends with. A
/// normalization weight is not: attn_norm is on blocks that never attend at
/// all -- LFM2 puts one on every short-convolution block -- and treating that
/// as attention would invent a cache for two blocks in three. The last two
/// lines are DeepSeek's latent attention, in pieces.
bool is_projection(std::string_view suffix) {
    static constexpr std::string_view kProjections[] = {
        "attn_k.weight",   "attn_v.weight",   "attn_q.weight",         "attn_qkv.weight",
        "attn_q_a.weight", "attn_q_b.weight", "attn_kv_a_mqa.weight",
        "attn_k_b.weight", "attn_v_b.weight", "attn_kv_b.weight",
    };
    return std::find(std::begin(kProjections), std::end(kProjections), suffix) != std::end(kProjections);
}

/// Which blocks keep a cache of their own, as llama.cpp decides it, rather
/// than attend over an earlier one's. A file says so as a map from each block
/// to the one whose cache it reads, or as a number of blocks at the end that
/// have none; Gemma 3n says nothing, and llama.cpp counts its first twenty.
std::vector<bool> caching_blocks(const gguf::File& gguf, const std::string& arch, std::size_t layers) {
    std::vector<bool> caching(layers, true);
    const std::vector<std::uint64_t> sources = unsigned_values(gguf, arch + ".attention.kv_source_map");
    if (sources.size() == layers) {
        for (std::size_t i = 0; i < layers; ++i) {
            caching[i] = sources[i] == i;
        }
        return caching;
    }
    const std::uint64_t shared = first_or(unsigned_values(gguf, arch + ".attention.shared_kv_layers"), 0);
    const std::size_t   from   = arch == "gemma3n" ? 20 : layers - std::min<std::size_t>(shared, layers);
    for (std::size_t i = from; i < layers; ++i) {
        caching[i] = false;
    }
    return caching;
}

/// What one block of the model looks like, gathered from its tensors.
struct BlockTensors {
    std::uint64_t weights = 0;

    // The width of the K and V projections, which is exactly the number of
    // cached elements per token: n_head_kv * head_dim, without having to know
    // either factor. Zero when the block has no separate K/V projection, which
    // is the case for a linear-attention block and for a fused QKV.
    std::uint64_t k_width = 0;
    std::uint64_t v_width = 0;

    bool has_projection = false;  ///< a Q/K/V projection: this block attends
    bool has_recurrent  = false;  ///< an ssm_* tensor: a state rather than a cache

    std::uint64_t conv_channels = 0;  ///< ssm_conv1d.weight's row count
    std::uint64_t conv_width    = 0;  ///< ssm_conv1d.weight's kernel size
};

}  // namespace

std::uint64_t ModelShape::sliding_cells(int n_ctx, int n_batch, bool window_cache, int sequences,
                                        bool own_caches) const {
    if (!window_cache || window == 0 || n_ctx <= 0) {
        return 0;
    }
    // llama.cpp's own sizing: a window for each sequence and one micro-batch
    // past them, which is at most 512 tokens, padded -- and never more than
    // the context. A cache of its own for each sequence is a window and a
    // micro-batch as many times over.
    const auto shared = static_cast<std::uint64_t>(std::max(1, sequences));
    if (own_caches) {
        return sliding_cells(std::max(1, n_ctx / std::max(1, sequences)), n_batch, true, 1) * shared;
    }
    return padded_cells(std::min(padded_cells(static_cast<std::uint64_t>(n_ctx)),
                                 static_cast<std::uint64_t>(window) * shared + micro_batch(n_batch)));
}

std::uint64_t ModelShape::kv_bytes(int n_ctx, std::uint64_t sliding) const {
    if (n_ctx <= 0 || kv_per_token == 0) {
        return 0;
    }
    const auto          cells = static_cast<std::uint64_t>(n_ctx);
    const std::uint64_t kept  = sliding > 0 ? std::min(sliding, cells) : cells;
    return (kv_per_token - sliding_kv_per_token) * cells + sliding_kv_per_token * kept;
}

std::uint64_t ModelShape::state_bytes() const {
    std::uint64_t total = 0;
    for (const ModelUnit& unit : units) {
        total += unit.state;
    }
    return total;
}

std::uint64_t ModelShape::unit_bytes(std::size_t index, int n_ctx, std::uint64_t sliding) const {
    if (index >= units.size()) {
        return 0;
    }
    const ModelUnit&    unit  = units[index];
    const auto          cells = static_cast<std::uint64_t>(std::max(0, n_ctx));
    const std::uint64_t kept  = unit.sliding && sliding > 0 ? std::min(sliding, cells) : cells;
    return unit.weights + unit.state + unit.kv_per_token * kept;
}

std::uint64_t ModelShape::logit_bytes(int sequences) const {
    return static_cast<std::uint64_t>(vocab) * static_cast<std::uint64_t>(outputs_at_once(sequences)) * sizeof(float);
}

std::uint64_t ModelShape::mask_bytes(int n_ctx, int n_batch, std::uint64_t sliding, bool flash) const {
    if (n_ctx <= 0 || kv_per_token == 0) {
        return 0;   // no cache to attend over
    }
    const std::uint64_t whole = padded_cells(static_cast<std::uint64_t>(n_ctx));
    const std::uint64_t kept  = sliding_kv_per_token == 0 ? 0 : sliding > 0 ? std::min(sliding, whole) : whole;
    const std::uint64_t rows  = micro_batch(n_batch);
    if (flash) {
        return (whole + kept) * rows * 2;
    }
    return (whole + kept + whole * heads) * rows * sizeof(float);
}

std::uint64_t ModelShape::working_bytes(int n_ctx, int n_batch, std::uint64_t sliding, bool flash,
                                        int copies) const {
    // Only what the graph is given is kept several times over. The scores the
    // heads write without flash attention are the graph's own.
    const std::uint64_t once  = mask_bytes(n_ctx, n_batch, sliding, flash);
    const std::uint64_t masks = mask_bytes(n_ctx, n_batch, sliding, true) * (flash ? 1 : 2);
    return kActivationAllowance + once + masks * static_cast<std::uint64_t>(std::max(1, copies) - 1);
}

std::uint64_t ModelShape::resident_bytes(int n_ctx, std::uint64_t sliding) const {
    // The input embedding is deliberately left in: this is what the model
    // costs, and the caller that cares which side of the bus it lands on
    // subtracts host_weights itself.
    return weights + tied_weights + kv_bytes(n_ctx, sliding) + state_bytes();
}

namespace {

ModelShape parse_model_shape(const std::filesystem::path& file) {
    ModelShape shape;

    std::error_code ec;
    shape.weights = std::filesystem::file_size(file, ec);
    if (ec) {
        shape.weights = 0;
        return shape;
    }

    // The header only: no tensor data is read.
    const std::optional<gguf::File> read = gguf::File::read(file);
    if (!read) {
        return shape;  // not a GGUF; the file size is still worth having
    }
    const gguf::File& gguf = *read;

    const std::string arch = gguf.text("general.architecture");
    if (arch.empty()) {
        return shape;
    }

    shape.arch     = arch;
    shape.in_parts = first_or(unsigned_values(gguf, "split.count"), 1) > 1;

    const auto key = [&arch](const char* suffix) { return arch + "." + suffix; };

    const std::uint64_t layers = first_or(unsigned_values(gguf, key("block_count")), 0);
    const std::uint64_t embd   = first_or(unsigned_values(gguf, key("embedding_length")), 0);
    const std::vector<std::uint64_t> all_heads = unsigned_values(gguf, key("attention.head_count"));
    const std::uint64_t heads  = first_or(all_heads, 0);
    // As many as the heads where the file does not say, as Pythia's do not.
    std::vector<std::uint64_t> kv_heads = unsigned_values(gguf, key("attention.head_count_kv"));
    if (kv_heads.empty()) {
        kv_heads = all_heads;
    }

    // Where a model states its head dimensions, use them. Deriving them as
    // embedding / heads is only right when the two happen to divide evenly,
    // which is not true of every architecture -- qwen3next states 256 against
    // an embedding of 2048 over 16 heads, which would derive as 128.
    const std::uint64_t key_len =
        first_or(unsigned_values(gguf, key("attention.key_length")),
                 heads > 0 ? embd / heads : 0);
    const std::uint64_t value_len =
        first_or(unsigned_values(gguf, key("attention.value_length")), key_len);
    // Latent attention (DeepSeek's MLA) caches one compressed row a token,
    // which llama.cpp keeps as the keys. There are no values to keep.
    const bool latent = first_or(unsigned_values(gguf, key("attention.key_length_mla")), 0) > 0
                     && first_or(unsigned_values(gguf, key("attention.value_length_mla")), 0) > 0;
    const std::uint64_t ssm_inner = first_or(unsigned_values(gguf, key("ssm.inner_size")), 0);
    const std::uint64_t ssm_state = first_or(unsigned_values(gguf, key("ssm.state_size")), 0);

    // The sliding window, and which blocks attend through it. A file without
    // the window's key is read as having none, which is what llama.cpp makes
    // of most of them too.
    const std::uint64_t window = first_or(unsigned_values(gguf, key("attention.sliding_window")), 0);
    const std::vector<bool> sliding =
        window > 0 ? sliding_blocks(gguf, arch, layers) : std::vector<bool>(layers, false);
    const std::vector<bool> caching = caching_blocks(gguf, arch, layers);

    // A looped model, Inkling 2 Mini's inkling2_loop: blocks [start, end) run
    // `count` times. llama.cpp counts every pass after the first as layers of
    // their own, after the real ones, and splits and offloads by that count:
    // 48 layers where the file has 24. Placed by the file's own 24, a model
    // that was meant to be half on a card had none of its weights there.
    const std::uint64_t passes     = first_or(unsigned_values(gguf, key("loop.count")), 0);
    const std::uint64_t loop_start = first_or(unsigned_values(gguf, key("loop.start")), 0);
    const std::uint64_t loop_end   = first_or(unsigned_values(gguf, key("loop.end")), 0);
    const bool          looped     = passes > 1 && loop_start < loop_end && loop_end <= layers;
    const std::uint64_t slots      = looped ? layers + (passes - 1) * (loop_end - loop_start) : layers;
    const auto looped_block = [&](std::uint64_t slot) {
        return loop_start + (slot - layers) % (loop_end - loop_start);
    };

    shape.layers  = static_cast<std::uint32_t>(layers);
    shape.heads   = all_heads.empty() ? 0
                                      : static_cast<std::uint32_t>(*std::max_element(all_heads.begin(), all_heads.end()));
    shape.window  = static_cast<std::uint32_t>(window);
    shape.trained = static_cast<std::uint32_t>(
        std::min<std::uint64_t>(first_or(unsigned_values(gguf, key("context_length")), 0),
                                std::numeric_limits<std::uint32_t>::max()));

    // The vocabulary, for the logits buffer. Its size is the length of the
    // token list rather than a key of its own in most files.
    if (const std::uint64_t tokens = gguf.length("tokenizer.ggml.tokens"); tokens > 0) {
        shape.vocab = static_cast<std::uint32_t>(tokens);
    } else {
        shape.vocab = static_cast<std::uint32_t>(
            first_or(unsigned_values(gguf, key("vocab_size")), 0));
    }

    // --- walk the tensor table ---------------------------------------------
    //
    // Every tensor is named, shaped and typed in the header, so what each
    // block weighs and whether it caches anything are both readable facts
    // rather than things to work out from the architecture. That matters most
    // for the hybrid models this would otherwise get badly wrong: a qwen3next
    // caches on one block in four, and charging it for all 48 invents 600 MB
    // of cache that is never allocated.
    std::vector<BlockTensors> blocks(layers);
    std::uint64_t output_weights = 0;
    std::uint64_t embedding      = 0;
    bool          own_output     = false;

    for (const gguf::Tensor& tensor : gguf.tensors()) {
        const std::string_view name(tensor.name);
        const std::uint64_t    size = tensor.size;
        const std::int64_t     ne[4] = {
            tensor.ne.size() > 0 ? tensor.ne[0] : 1, tensor.ne.size() > 1 ? tensor.ne[1] : 1,
            tensor.ne.size() > 2 ? tensor.ne[2] : 1, tensor.ne.size() > 3 ? tensor.ne[3] : 1,
        };

        std::string_view suffix;
        const std::int64_t block = block_of(name, suffix);
        if (block < 0 || block >= static_cast<std::int64_t>(layers)) {
            if (is_input_table(name)) {
                // Never offloaded, whatever n_gpu_layers says. See
                // ModelShape::host_weights.
                shape.host_weights += size;
            } else {
                output_weights += size;
            }
            embedding  = name == "token_embd.weight" ? size : embedding;
            own_output = own_output || name == "output.weight";
            continue;
        }

        BlockTensors& into = blocks[static_cast<std::size_t>(block)];
        into.weights += size;

        if (is_projection(suffix)) {
            into.has_projection = true;
            // ne[1] of the K projection is n_head_kv * head_dim -- the cached
            // width per token, read without needing either factor.
            if (suffix == "attn_k.weight") {
                into.k_width = static_cast<std::uint64_t>(ne[1]);
            } else if (suffix == "attn_v.weight") {
                into.v_width = static_cast<std::uint64_t>(ne[1]);
            }
        }
        if (suffix.substr(0, 4) == "ssm_") {
            into.has_recurrent = true;
            if (suffix == "ssm_conv1d.weight") {
                into.conv_width    = static_cast<std::uint64_t>(ne[0]);
                into.conv_channels = static_cast<std::uint64_t>(ne[1]);
            }
        }
    }

    // --- turn that into placeable units ------------------------------------
    //
    // The cache per layer stated by the header, for a block whose own tensors
    // did not say. Zero for a layer a hybrid model lists as having no cache.
    const auto stated_kv = [&](std::uint64_t index) {
        const std::uint64_t count =
            kv_heads.size() == 1
                ? kv_heads.front()
                : (index < kv_heads.size() ? kv_heads[static_cast<std::size_t>(index)] : 0);
        return caching[static_cast<std::size_t>(index)] ? count * (key_len + (latent ? 0 : value_len)) * kKvElementBytes
                                                        : 0;
    };

    const bool have_tensors =
        std::any_of(blocks.begin(), blocks.end(),
                    [](const BlockTensors& block) { return block.weights > 0; });

    if (have_tensors) {
        shape.units.reserve(layers + 1);
        for (std::uint64_t index = 0; index < layers; ++index) {
            const BlockTensors& block = blocks[static_cast<std::size_t>(index)];
            ModelUnit unit;
            unit.weights = block.weights;

            if (!caching[static_cast<std::size_t>(index)]) {
                shape.shared_caches = shape.shared_caches || block.has_projection;
            } else if (block.k_width > 0 && !latent) {
                unit.kv_per_token = (block.k_width + block.v_width) * kKvElementBytes;
            } else if (block.has_projection && !block.has_recurrent) {
                // A fused QKV projection, or a latent one: the widths are not
                // in the tensors, so fall back to what the header states.
                unit.kv_per_token = stated_kv(index);
            }

            if (block.has_recurrent) {
                // The convolution window, plus the SSM state itself. Both are
                // f32 and both are per sequence, of which Crucible runs one.
                const std::uint64_t conv =
                    block.conv_width > 1 ? (block.conv_width - 1) * block.conv_channels : 0;
                unit.state = (conv + ssm_inner * ssm_state) * kStateElementBytes;
            }
            unit.sliding = sliding[static_cast<std::size_t>(index)] && unit.kv_per_token > 0;

            shape.kv_per_token += unit.kv_per_token;
            shape.sliding_kv_per_token += unit.sliding ? unit.kv_per_token : 0;
            shape.units.push_back(unit);
        }
        // A looped model's further passes, as llama.cpp lays them out: after
        // the blocks, one slot per block per pass, each with a cache and a
        // state of its own and the weights of the block it repeats, which
        // stay with that block. So they are placed like layers and weigh
        // only what they cache.
        for (std::uint64_t slot = layers; slot < slots; ++slot) {
            ModelUnit unit = shape.units[static_cast<std::size_t>(looped_block(slot))];
            unit.weights   = 0;
            shape.kv_per_token += unit.kv_per_token;
            shape.sliding_kv_per_token += unit.sliding ? unit.kv_per_token : 0;
            shape.units.push_back(unit);
        }
        shape.tied_weights = own_output ? 0 : embedding;
        shape.units.push_back(ModelUnit{output_weights + shape.tied_weights, 0, 0, false});
    } else {
        // A file with metadata but no tensor table. Nothing here can be placed
        // layer by layer, so `units` stays empty and the split falls back to
        // dividing proportionally -- but the cache is still worth knowing, and
        // the header alone is enough for that.
        for (std::uint64_t slot = 0; slot < slots; ++slot) {
            const std::uint64_t index = slot < layers ? slot : looped_block(slot);
            shape.kv_per_token += stated_kv(index);
            shape.sliding_kv_per_token += sliding[static_cast<std::size_t>(index)] ? stated_kv(index) : 0;
        }
    }

    shape.layers = static_cast<std::uint32_t>(slots);
    shape.looped = looped;
    shape.known  = layers > 0;
    return shape;
}

/// A header already read, and the file as it was when it was.
struct ReadShape {
    std::uintmax_t                  size = 0;
    std::filesystem::file_time_type written;
    ModelShape                      shape;
};

}  // namespace

ModelShape read_model_shape(const std::filesystem::path& file) {
    // Read once per file rather than once per question: a load asks a dozen
    // times -- the split, each check, each context tried -- and a header with
    // a large vocabulary in it is tens of milliseconds to read. The file's
    // size and time say when the one kept is stale.
    std::error_code ec;
    const std::uintmax_t size = std::filesystem::file_size(file, ec);
    const auto written = ec ? std::filesystem::file_time_type{} : std::filesystem::last_write_time(file, ec);
    if (ec) {
        return parse_model_shape(file);   // not there: nothing worth keeping
    }
    static std::mutex                       mutex;
    static std::map<std::string, ReadShape> known;
    const std::string key = file.string();
    {
        const std::lock_guard<std::mutex> lock(mutex);
        const auto found = known.find(key);
        if (found != known.end() && found->second.size == size && found->second.written == written) {
            return found->second.shape;
        }
    }
    ModelShape shape = parse_model_shape(file);
    const std::lock_guard<std::mutex> lock(mutex);
    if (known.size() >= 64) {
        known.clear();   // a config names a handful; this many is a scan of a folder
    }
    known[key] = ReadShape{size, written, shape};
    return shape;
}

}  // namespace crucible
