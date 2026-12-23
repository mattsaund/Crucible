// SPDX-License-Identifier: MIT
#include "crucible/runner/cards.hpp"

#include <algorithm>
#include <cstdlib>
#include <optional>
#include <sstream>

#include "crucible/runtime/devices.hpp"
#include "crucible/util/subprocess.hpp"

namespace crucible::runner {
namespace {

std::string trimmed(const std::string& text) {
    const std::size_t first = text.find_first_not_of(" \t\r\n");
    return first == std::string::npos ? std::string() : text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
}

/// Whether two PCI addresses are one slot, however each was written: ggml's
/// "0000:06:00.0" is the driver's "00000000:06:00.0".
bool same_slot(const std::string& a, const std::string& b) {
    const std::optional<pci::Address> left  = pci::parse_bus_id(a);
    const std::optional<pci::Address> right = pci::parse_bus_id(b);
    return left && right && *left == *right;
}

}  // namespace

namespace detail {

std::vector<Card> read_cards(std::string_view printed) {
    std::vector<Card> out;
    std::string       line;
    for (std::istringstream lines{std::string(printed)}; std::getline(lines, line);) {
        std::vector<std::string> cells;
        std::string              cell;
        for (std::istringstream row(line); std::getline(row, cell, ',');) {
            cells.push_back(trimmed(cell));
        }
        if (cells.size() < 5 || cells[1].rfind("GPU-", 0) != 0) {
            continue;
        }
        const auto bytes = [](const std::string& megabytes) {
            return static_cast<std::uint64_t>(std::strtoull(megabytes.c_str(), nullptr, 10)) << 20;
        };
        out.push_back({cells[0], cells[1], cells[2], bytes(cells[3]), bytes(cells[4])});
    }
    return out;
}

std::vector<Card> in_order(std::vector<Card> cards, const std::vector<std::string>& first) {
    const auto rank = [&first](const Card& card) {
        const auto found = std::find_if(first.begin(), first.end(),
                                        [&card](const std::string& slot) { return same_slot(slot, card.pci); });
        return found - first.begin();
    };
    std::stable_sort(cards.begin(), cards.end(), [&rank](const Card& a, const Card& b) {
        const auto x = rank(a);
        const auto y = rank(b);
        return x != y ? x < y : a.free > b.free;
    });
    return cards;
}

}  // namespace detail

std::vector<Card> cards_here(const std::vector<std::string>& first) {
    std::vector<Card> cards;
    if (!machine_here().nvidia.empty()) {
        const util::Ran ran = util::run({"nvidia-smi", "--query-gpu=name,uuid,pci.bus_id,memory.total,memory.free",
                                         "--format=csv,noheader,nounits"},
                                        {}, {}, 15);
        if (ran.started && ran.status == 0) {
            cards = detail::read_cards(ran.output);
        }
        const std::vector<NvidiaCard>& shown = machine_here().nvidia;
        cards.erase(std::remove_if(cards.begin(), cards.end(),
                                   [&shown](const Card& card) {
                                       return std::none_of(shown.begin(), shown.end(), [&card](const NvidiaCard& one) {
                                           return one.uuid == card.uuid;
                                       });
                                   }),
                    cards.end());
    }
    // The rest as ggml sees them: an AMD or Intel card, a Mac's own.
    for (const ComputeDevice& gpu : gpu_devices()) {
        if (std::any_of(cards.begin(), cards.end(),
                        [&gpu](const Card& card) { return card.name == gpu.description || same_slot(card.pci, gpu.device_id); })) {
            continue;
        }
        cards.push_back({gpu.description, {}, gpu.device_id, gpu.memory_total, gpu.memory_free});
    }
    return detail::in_order(std::move(cards), first);
}

Placement place(std::uint64_t bytes, const std::vector<Card>& cards, bool divides) {
    Placement out;
    if (cards.empty()) {
        return out;
    }
    for (const Card& card : cards) {
        // One that does not say what is free is taken at its size, and one
        // that says neither is as good as any.
        const std::uint64_t free = card.free > 0 || card.total > 0 ? card.free : bytes;
        if (free >= bytes) {
            return {{card}, true, true};
        }
        out.ever = out.ever || card.total >= bytes;
    }
    if (!divides) {
        // The one it comes closest to fitting on, for the runtime to say no.
        const auto most = std::max_element(cards.begin(), cards.end(),
                                           [](const Card& a, const Card& b) { return a.total < b.total; });
        out.cards = {*most};
        return out;
    }
    std::uint64_t free  = 0;
    std::uint64_t total = 0;
    for (const Card& card : cards) {
        free  += card.free;
        total += card.total;
    }
    out.cards = cards;
    out.fits  = free >= bytes;
    out.ever  = out.ever || total >= bytes;
    return out;
}

}  // namespace crucible::runner
