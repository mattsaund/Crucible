// SPDX-License-Identifier: MIT
//
// Which cards a model goes on, for a runtime that is not llama.cpp.
//
// llama.cpp in the program is told layer by layer where to put a model. A
// runtime of its own is told which cards it may see, and does the rest: one,
// when the model fits on one, since a model in one piece is faster than the
// same one in two, and all of them when it does not and the runtime can
// divide it.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "crucible/runner/machine.hpp"

namespace crucible::runner {

/// A card a model is to run on, in every way a runtime may name one.
struct Card {
    std::string   name;    ///< "NVIDIA GeForce RTX 4070"
    std::string   uuid;    ///< an NVIDIA card's, or empty
    std::string   pci;     ///< where it sits, as the driver writes it; may be empty
    std::uint64_t total = 0;
    std::uint64_t free  = 0;

    bool operator==(const Card&) const = default;
};

/// The cards of this machine, with what is free on them now. `first` are the
/// ones to go to before the rest, by their PCI addresses; without any, the one
/// with the most free.
std::vector<Card> cards_here(const std::vector<std::string>& first = {});

/// Where a model that takes `bytes` goes among `cards`, the preferred first.
struct Placement {
    std::vector<Card> cards;          ///< empty: it does not go on a card
    bool              fits = false;   ///< there is room now
    bool              ever = false;   ///< there would be, with nothing else on them

    /// It goes on a card and there is no room now: what is there would have to
    /// go. Nothing has to for one that runs on the processor.
    bool crowded() const { return !fits && !cards.empty(); }
};
Placement place(std::uint64_t bytes, const std::vector<Card>& cards, bool divides);

namespace detail {

/// What `nvidia-smi --query-gpu=name,uuid,pci.bus_id,memory.total,memory.free
/// --format=csv,noheader,nounits` printed, in megabytes.
std::vector<Card> read_cards(std::string_view printed);

/// `cards` with the ones at `first` before the rest, and the rest by what is
/// free on them.
std::vector<Card> in_order(std::vector<Card> cards, const std::vector<std::string>& first);

}  // namespace detail

}  // namespace crucible::runner
