// SPDX-License-Identifier: MIT
//
// What this machine is, as far as choosing a runtime goes: which system,
// which processor, and which cards on which driver.
//
// A struct rather than questions asked where they come up, so that what each
// runtime does on a Mac, on Windows and on a machine with an AMD card can be
// tested on any of them.
#pragma once

#include <string>
#include <vector>

namespace crucible::runner {

/// One NVIDIA card, as its driver describes it.
struct NvidiaCard {
    std::string name;
    std::string uuid;             ///< "GPU-8843...", what CUDA_VISIBLE_DEVICES takes
    std::string pci;              ///< "00000000:06:00.0"
    int         capability = 0;   ///< its compute capability: 120 for 12.0
};

struct Machine {
    std::string os;     ///< "linux", "macos", "windows"
    std::string arch;   ///< "x64", "arm64"

    std::vector<NvidiaCard> nvidia;
    int driver = 0;   ///< the NVIDIA driver's major version: 580, or 0
    int cuda   = 0;   ///< the newest CUDA that driver runs: 130 for 13.0, or 0

    /// The compute capability of the first card the driver lists, whether or
    /// not this program is shown it, or 0: see max_uses in catalog.cpp.
    int first_capability = 0;

    bool amd   = false;   ///< an AMD graphics card is here
    bool intel = false;   ///< an Intel one, or a processor's own Intel graphics

    /// A g++ that NVIDIA's compiler works with, 15 or older, or empty: what a
    /// runtime that compiles its kernels here compiles the rest with.
    std::string gxx;

    /// A gcc or a clang, of whatever age, which PyTorch's compiler for the
    /// card builds a small part of itself with.
    bool cc = false;

    /// A Mac has Apple's command line tools, or Xcode.
    bool mac_tools = false;

    bool linux() const { return os == "linux"; }
    bool macos() const { return os == "macos"; }
    bool windows() const { return os == "windows"; }
    bool x64() const { return arch == "x64"; }
    bool arm64() const { return arch == "arm64"; }

    /// The least of its NVIDIA cards, by compute capability: what a build
    /// made for one generation has to be made for to run on all of them. 0
    /// with none.
    int least_capability() const;
};

/// This machine. Asks the NVIDIA driver once and keeps the answer.
const Machine& machine_here();

/// The newest CUDA a driver is known to run, by its major version: a driver
/// runs its own CUDA and everything older. What the driver says of itself
/// goes before this.
int cuda_of_driver(int driver);

namespace detail {

/// The cards in what `nvidia-smi --query-gpu=name,uuid,pci.bus_id,
/// compute_cap,driver_version --format=csv,noheader` printed.
void read_nvidia(const std::string& printed, Machine& machine);

/// Keep only the cards CUDA_VISIBLE_DEVICES shows, "1,2" or "GPU-8f3a...":
/// one that was hidden from Crucible is hidden from what it starts. A number
/// is a card's place in the driver's own list.
void keep_shown(const std::string& setting, Machine& machine);

/// Whether a g++ that says it is `version` ("14.4.0", "16") is one NVIDIA's
/// compiler works with.
bool gxx_will_do(const std::string& version);

/// The CUDA version in the head of what `nvidia-smi` prints by itself: 135
/// for "CUDA UMD Version: 13.5", as newer ones call it, or "CUDA Version:
/// 12.8". 0 when it says none.
int cuda_in(const std::string& printed);

}  // namespace detail

}  // namespace crucible::runner
