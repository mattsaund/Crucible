// SPDX-License-Identifier: MIT
//
// Turning the GPU split setting into the numbers llama.cpp wants.
//
// Kept apart from Config because it needs the device list, which does not
// exist until a runtime has been loaded -- so this runs on the engine thread
// at load time, not when the config is parsed.
#pragma once

#include <string>
#include <vector>

#include "crucible/config/config.hpp"
#include "crucible/runtime/devices.hpp"

namespace crucible {

/// Translate the machine-wide GPU settings into per-model load parameters.
///
/// Two independent things happen here:
///
///   * The memory policy -- GpuConfig::gpu_only and ::vram_only -- is stamped
///     onto every model, whatever the split mode is. Whether the processor
///     does any of the computing is not a question about how many cards there
///     are.
///   * `tensor_split` and `main_gpu` are filled in from the split mode. That
///     part is a no-op in "auto" mode, which leaves any hand-written
///     `tensor_split` in the config file exactly as it was -- except on cards
///     whose links differ, where a model without one is planned fastest
///     link first. See split_policy.
///
/// Returns a one-line description of the split that was applied, for the log
/// and the settings screen, or an empty string when the split was left alone.
std::string apply_gpu_policy(Config& config);

/// Re-plan one model's split against the video memory that is free right now.
///
/// apply_gpu_policy runs once, at startup, against a device list nothing has
/// been loaded onto yet. By the time an expert is actually loaded that picture
/// is out of date twice over: the delegator has taken a gigabyte, and the
/// desktop's own use of the display card moves by more than that on its own.
/// A plan made from the old numbers hands a card more than it still has, and
/// the load fails at the last allocation with the whole model already uploaded.
///
/// So this runs immediately before every load, from ModelHost, which is the one
/// place every load goes through. Returns the same one-line description
/// apply_gpu_policy does, or an empty string when the mode leaves splits alone.
std::string refresh_gpu_split(ModelParams& params, const GpuConfig& gpu);

/// The same, planned from `fit` rather than from the model's header: a fit
/// calibrated by a dry run of the load. See calibrated_fit.
std::string refresh_gpu_split(ModelParams& params, const GpuConfig& gpu, const ModelFit& fit);

/// What a load of `params` asks of `cards` cards by its model's header: the
/// figures refresh_gpu_split plans from, sliding window and all.
ModelFit model_fit(const ModelParams& params, std::size_t cards = 1);

/// How `params` is divided over `gpus` in `mode`, planned from its model's
/// header. What each card works in is more over several of them than on one
/// (input_copies), so a model is planned for one card first, and kept there
/// when it fits.
GpuPlan plan_from_header(GpuSplitMode mode, const std::vector<ComputeDevice>& gpus, const std::vector<int>& order,
                         int main_gpu, const ModelParams& params);

/// How a model is divided over `gpus`: the mode it is planned in and the
/// order of cards a priority plan fills.
struct SplitPolicy {
    GpuSplitMode     mode = GpuSplitMode::Auto;
    std::vector<int> order;
};

/// The mode and order `params` is planned in on `gpus`: the configured ones,
/// except that "auto" over cards whose links differ (see links_differ) plans
/// as "priority" with no order written -- the fastest link first, then the
/// larger card -- for a model with no split of its own in the config.
///
/// Because llama.cpp's own split divides by what each card has free and
/// knows nothing of links: on cards on sixteen lanes and on one, it put most
/// of gpt-oss-20b on the one-lane cards, and the load took 13.5 s from
/// memory and 36 s from the disk, against 5.9 and 22.8 filled fastest first.
SplitPolicy split_policy(const GpuConfig& gpu, const ModelParams& params, const std::vector<ComputeDevice>& gpus);

/// Put the delegator on the one card it belongs on.
///
/// Not a split: the delegator is a small model that lives for the whole session
/// and answers in sixteen tokens, so dividing it buys nothing and costs a
/// pipeline hop per decision. What matters more is that a delegator spread over
/// three cards takes a bite out of all three, which is exactly the memory an
/// expert needs to be whole in -- and the expert is the model that will not fit
/// if anything goes wrong.
///
/// The card is the last one in the priority order, since that is the one
/// experts reach last. Without a priority order it is `main_gpu`. In "auto"
/// mode it does nothing at all: that mode is the user handing the decision to
/// llama.cpp, and this is a decision.
void place_delegator(ModelParams& params, const GpuConfig& gpu);

/// Every card the delegator `params` could have to itself, in the order to
/// try them: the one place_delegator names, then the others by free memory,
/// most first. "One card only" offers only that card, and "auto" none where
/// split_policy leaves it auto -- both are the user saying where models go.
/// Empty with fewer than two cards.
///
/// Because "a small model" is an assumption, not a rule: a delegator can be
/// a 20B, and pinned to a 12 GB card it does not fit while a 16 GB one beside
/// it sits there with room.
std::vector<int> delegator_cards(const GpuConfig& gpu, const ModelParams& params);

/// Put a model wholly on one card, by device index.
void pin_to_card(ModelParams& params, int device);

/// Whether llama.cpp's direct I/O reads past the page cache here. Only on
/// Linux, where it opens the file O_DIRECT. On macOS and Windows it opens the
/// file buffered whatever it is asked (llama-mmap.cpp), so a load asked for
/// direct I/O is only one without a mapping. The cache keeps its copy all the
/// same, and on a Mac the weights are read into buffers of their own, where
/// a mapping hands the GPU the cache's pages as they are.
#if defined(__linux__)
inline constexpr bool kDirectIoReal = true;
#else
inline constexpr bool kDirectIoReal = false;
#endif

namespace detail {

/// The memory settings stamped onto one model, as apply_gpu_policy stamps
/// them on a machine with a GPU or without one.
void stamp_memory(ModelParams& params, const GpuConfig& gpu, bool have_gpu);

}  // namespace detail

}  // namespace crucible
