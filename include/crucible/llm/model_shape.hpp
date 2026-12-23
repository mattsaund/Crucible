// SPDX-License-Identifier: MIT
//
// What a GGUF says about itself, read without loading it.
//
// Two things need to know how much room a model will want before committing to
// it: the GPU split, which fills cards in order and therefore has to know when
// one is full, and the "Dedicated VRAM only" check, which refuses a model
// rather than letting the driver spill it into system RAM.
//
// Both used to guess -- a flat fraction of the file size -- and a guess is
// exactly wrong here. Too generous and it refuses models that fit; too mean and
// it waves through ones that do not. A 32 GB model was refused on 34.8 GB of
// free VRAM because a 25% allowance invented eight gigabytes of overhead that
// were never going to be used.
//
// The real numbers are in the file. GGUF puts its metadata at the front --
// including the name, shape and type of every tensor -- ggml can read it
// without touching tensor data, and it costs about 50 ms even for a 34 GB
// model. So nothing here is estimated that can be read, and the two figures
// that genuinely cannot be (the compute buffers) are named as allowances.
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace crucible {

/// One piece of a model as llama.cpp places it: a whole block, or the output.
///
/// llama.cpp divides a model by layer, never by byte. `tensor_split` is turned
/// into cumulative fractions and block `i` goes to the first device whose
/// fraction exceeds `i / (n_block + 1)`, so a plan expressed in bytes only ever
/// lands on the nearest whole block -- a 680 MB step on a 48-block model, which
/// is enough to overfill a card that the arithmetic said had room. Planning in
/// these units instead removes the rounding altogether.
///
/// The list runs in llama.cpp's own placement order: block 0 first, the output
/// last. See ModelShape::units.
struct ModelUnit {
    std::uint64_t weights      = 0;  ///< the tensors in this unit
    std::uint64_t kv_per_token = 0;  ///< 0 for a block that keeps no KV cache
    std::uint64_t state        = 0;  ///< recurrent (SSM) state, fixed size
    bool          sliding      = false;  ///< attends to the last ModelShape::window tokens only
};

/// The parts of a model's memory footprint that are knowable before loading.
struct ModelShape {
    /// False when the file is missing, is not a GGUF, or does not carry the
    /// keys this needs. Callers fall back to their own conservative guess
    /// rather than refusing something they cannot measure.
    bool known = false;

    std::string arch;           ///< what the file calls its kind of model, "gpt-oss"

    /// Whether the model is in several files, of which this is one: what is
    /// read here is then its first part's alone.
    bool in_parts = false;

    std::uint64_t weights = 0;  ///< the file, which is what the tensors weigh
    std::uint32_t layers  = 0;

    /// Whether the model runs some of its blocks more than once (Inkling's
    /// loop.count). `layers` then counts every pass, as llama.cpp lays them
    /// out, and a pass uses the weights of a block that can be on another
    /// card from its own cache.
    bool looped = false;

    /// Whether some layers attend over the cache of an earlier one instead of
    /// one of their own (Gemma 3n and 4's small ones). Divided over several
    /// cards, a cache is then copied to the others as it is read, 500 MiB to
    /// 5 GiB of buffers the header says nothing of.
    bool shared_caches = false;

    std::uint32_t vocab   = 0;
    std::uint32_t heads   = 0;  ///< attention heads, the most of any block

    /// The context the model was trained to, or zero when the file does not
    /// say: as far as a context grown to fit the cards may go.
    std::uint32_t trained = 0;

    /// The input embeddings, which llama.cpp keeps in system memory whatever
    /// the offload settings say -- "there is very little benefit to offloading
    /// the input layer", llama-model.cpp. They are part of `weights` but never
    /// part of what a card is asked to hold, so they are named separately
    /// rather than counted against video memory. One table for most models;
    /// Gemma 4 E2B has a second, for every layer, larger than all the rest.
    std::uint64_t host_weights = 0;

    /// What the card with the output holds of `host_weights` as well. A model
    /// with no output table of its own uses the input embedding for one, and
    /// llama.cpp then loads that table twice, once for each end.
    std::uint64_t tied_weights = 0;

    /// Bytes of KV cache one token of context costs, summed over every layer.
    /// Zero for an architecture whose attention shape could not be read.
    std::uint64_t kv_per_token = 0;

    /// How far back a sliding-window layer attends, in tokens, or zero for a
    /// model without such layers. gpt-oss attends 128 back on every other
    /// layer; flint 513 back on most of its 49.
    std::uint32_t window = 0;

    /// The part of `kv_per_token` on the sliding-window layers: what a window
    /// cache stops charging for every token past the window.
    std::uint64_t sliding_kv_per_token = 0;

    /// Every placeable unit, in llama.cpp's order: `layers` blocks then the
    /// output. Empty when the tensor table could not be read, which is the
    /// signal to fall back to proportional splitting.
    std::vector<ModelUnit> units;

    /// How many cells a sliding-window layer keeps in a context of `n_ctx`.
    ///
    /// llama.cpp keeps the whole context on those layers too unless told not
    /// to (swa_full), because a cache holding only the window cannot be
    /// rewound past it. Told not to, it keeps the window and one batch beyond
    /// it, padded to 256: 1280 cells for flint, against 32768 at 32K -- a
    /// window for each of the context's `sequences`, and the batch once more
    /// for each when they have caches of their own. Zero, which every figure
    /// below reads as the whole context, when `window_cache` is off or the
    /// model has no sliding window.
    std::uint64_t sliding_cells(int n_ctx, int n_batch, bool window_cache, int sequences = 1,
                                bool own_caches = false) const;

    /// KV cache at `n_ctx` tokens. `sliding` is what each sliding-window
    /// layer keeps instead of the whole context; see sliding_cells.
    std::uint64_t kv_bytes(int n_ctx, std::uint64_t sliding = 0) const;

    /// The recurrent state a hybrid model keeps: fixed-size, independent of
    /// the context length, and zero for an ordinary transformer.
    std::uint64_t state_bytes() const;

    /// What one unit costs on the card that holds it, cache included.
    std::uint64_t unit_bytes(std::size_t index, int n_ctx, std::uint64_t sliding = 0) const;

    /// The scores the output's card writes: one for every word the model knows,
    /// for each output a pass of a context with `sequences` may ask for (see
    /// outputs_at_once). It lives only on the card holding the output unit,
    /// which is why it is not part of what every card pays.
    std::uint64_t logit_bytes(int sequences) const;

    /// The attention masks a graph reads, on one card: a row as wide as the
    /// cache for every token of the micro-batch, and with sliding-window
    /// layers a second as wide as theirs. Two bytes a cell with flash
    /// attention: 128 MiB at 128K, or 256 for a model with both. Without it a
    /// mask takes twice that, and every head writes out its scores as well.
    /// `n_ctx` and `sliding` are one cache's, where each sequence has its own.
    std::uint64_t mask_bytes(int n_ctx, int n_batch, std::uint64_t sliding, bool flash) const;

    /// What one card works in, beside what it holds of the model: the masks,
    /// `copies` times over (see input_copies in runtime/devices.hpp), and an
    /// allowance for the rest. That part depends on the compute graph and on
    /// the backend, neither of which is in the header.
    std::uint64_t working_bytes(int n_ctx, int n_batch, std::uint64_t sliding, bool flash, int copies) const;

    /// The weights a card is asked to hold: the file's, less what stays in
    /// system memory, and what is there twice.
    std::uint64_t card_weights() const { return weights - host_weights + tied_weights; }

    /// Weights plus cache and state -- the part that is divided between cards,
    /// since all of it follows the layers. What a card works in does not: see
    /// working_bytes.
    std::uint64_t resident_bytes(int n_ctx, std::uint64_t sliding = 0) const;
};

/// Read `file`'s header. Cheap: metadata only, no tensor data.
ModelShape read_model_shape(const std::filesystem::path& file);

}  // namespace crucible
