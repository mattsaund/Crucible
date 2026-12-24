// SPDX-License-Identifier: MIT
//
// Reading a model's weights onto the cards, all of them at once.
//
// llama.cpp sends a model to one card, then the next. A model split over
// three cards waited for the three in a row, and two of them on this
// machine's kind of board sit on one PCIe lane each, at 0.85 GB a second: a
// 31 GB model took 35 seconds, 26 of them spent on those two, one after the
// other. Read here, each card has readers of its own that take the next piece
// of its part of the file and send it over, so the load lasts as long as the
// slowest card and not as long as all of them together, and the disk is asked
// for several pieces at a time, which is how a drive of this kind is fast.
//
// llama.cpp still decides where everything goes. It hands over the list of
// weights where it would have loaded them itself: see cmake/CrucibleLlama.cmake.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "crucible/llm/chat_model.hpp"

struct ggml_backend_buffer_type;
struct ggml_tensor;

namespace crucible::weights {

/// One weight: which file of the model it is in, from where, and how long.
struct Weight {
    ggml_tensor*  tensor = nullptr;
    std::uint64_t file   = 0;
    std::uint64_t offset = 0;
    std::uint64_t size   = 0;
};

/// Part of one weight, in a stretch of the file read in one go.
struct Piece {
    std::size_t   weight = 0;   ///< which of the weights
    std::uint64_t at     = 0;   ///< where in the weight it goes
    std::uint64_t from   = 0;   ///< where in the stretch it is
    std::uint64_t size   = 0;
};

/// A stretch of the file read in one go, and what of it is wanted.
struct Stretch {
    std::uint64_t      file   = 0;
    std::uint64_t      offset = 0;
    std::uint64_t      size   = 0;
    std::vector<Piece> pieces;
};

/// `weights` as stretches of at most `most` bytes, in the order of the file:
/// small ones side by side share one, and a large one is cut over several.
/// Every byte of every weight is in exactly one.
std::vector<Stretch> stretches_of(const std::vector<Weight>& weights, std::uint64_t most);

/// Whether this build's llama.cpp hands its weights over. False where it is
/// newer than Crucible knows, and loads go the way llama.cpp does them.
bool available();

/// While this lives, a model this thread has llama.cpp load has its weights
/// read here. The load has to be asked for without a mapping
/// (LLAMA_LOAD_MODE_NONE): a mapped one keeps its own way.
class Loader {
public:
    /// `file` is the model's, or the first of one in several files. `cached`
    /// says the page cache holds most of it, so that it is read from there
    /// rather than from the disk.
    Loader(std::string file, bool cached, ProgressCallback progress, CancelCallback cancel);
    ~Loader();

    Loader(const Loader&)            = delete;
    Loader& operator=(const Loader&) = delete;

    /// Load `weights` where they are to go. True when every one is there.
    /// False when it was stopped, or could not be: see error().
    bool load(const std::vector<Weight>& weights);

    /// What went wrong, when it was not a stop.
    const std::string& error() const { return error_; }

    /// Whether llama.cpp handed anything over.
    bool used() const { return used_; }

    /// What it handed over, each where it was put.
    const std::vector<Weight>& given() const { return given_; }

    /// Where the time went, for the log: "6.0 GB to CUDA0 in 1.4 s, 4.9 GB to
    /// CUDA1 in 5.8 s".
    const std::string& said() const { return said_; }

private:
    std::string      file_;
    bool             cached_ = false;
    ProgressCallback progress_;
    CancelCallback   cancel_;
    std::string      error_;
    std::string      said_;
    bool             used_ = false;
    std::vector<Weight> given_;
    Loader*          before_ = nullptr;
};

/// While this lives, memory a card reads for itself is asked of its driver in
/// pieces of 64 MiB, or of one weight where that is larger, and not in blocks
/// of 4 GiB.
///
/// It is where the layers left on the processor go when a card has the others.
/// The driver has the kernel find it every page of a block in one call, and
/// nothing else in the program gets memory until that returns, the window's
/// next frame included: 825 ms for a block of 4 GiB on this machine, 13 for
/// one of 64 MiB, and as long in all either way.
class PinnedInPieces {
public:
    /// Every card's own kind of it.
    PinnedInPieces();
    explicit PinnedInPieces(const std::vector<ggml_backend_buffer_type*>& kinds);
    ~PinnedInPieces();

    PinnedInPieces(const PinnedInPieces&)            = delete;
    PinnedInPieces& operator=(const PinnedInPieces&) = delete;

private:
    struct Changed {
        ggml_backend_buffer_type* kind = nullptr;
        std::size_t (*was)(ggml_backend_buffer_type*) = nullptr;
    };
    std::vector<Changed> changed_;
};

}  // namespace crucible::weights
