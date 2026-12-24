// SPDX-License-Identifier: MIT
#include "crucible/runner/machine.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <system_error>

#include "crucible/runtime/devices.hpp"
#include "crucible/util/subprocess.hpp"

namespace crucible::runner {
namespace {

std::string trimmed(const std::string& text) {
    const std::size_t first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        return {};
    }
    return text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
}

/// The makers of the graphics cards Linux lists, by their PCI numbers. The
/// kernel lists a card whether or not anything here can use it, which is the
/// question: a runtime that brings its own driver can.
void read_makers(Machine& machine) {
#if defined(__linux__)
    std::error_code ec;
    for (std::filesystem::directory_iterator it("/sys/class/drm", ec), end; !ec && it != end; it.increment(ec)) {
        std::ifstream in(it->path() / "device" / "vendor");
        std::string   vendor;
        if (in >> vendor) {
            machine.amd   = machine.amd || vendor == "0x1002";
            machine.intel = machine.intel || vendor == "0x8086";
        }
    }
#endif
    // And the ones ggml found, by name, which is all there is elsewhere.
    for (const ComputeDevice& card : gpu_devices()) {
        const std::string& name = card.description;
        machine.amd   = machine.amd || name.find("AMD") != std::string::npos || name.find("Radeon") != std::string::npos;
        machine.intel = machine.intel || name.find("Intel") != std::string::npos;
    }
}

/// The system's own g++, or an older one kept beside it, which is what a
/// system newer than NVIDIA's compiler has them for.
std::string find_gxx() {
    for (const char* name : {"g++", "g++-15", "g++-14", "g++-13", "g++-12", "g++-11"}) {
        if (!util::on_path(name)) {
            continue;
        }
        const util::Ran ran = util::run({name, "-dumpversion"}, {}, {}, 10);
        if (!ran.started || ran.status != 0 || !detail::gxx_will_do(ran.output)) {
            continue;
        }
        // By its whole path: NVIDIA's compiler takes a name for a file here.
        const char* path = std::getenv("PATH");
        std::string folder;
        for (std::istringstream folders(path != nullptr ? path : ""); std::getline(folders, folder, ':');) {
            std::error_code ec;
            if (!folder.empty() && std::filesystem::is_regular_file(std::filesystem::path(folder) / name, ec)) {
                return (std::filesystem::path(folder) / name).string();
            }
        }
    }
    return {};
}

}  // namespace

int Machine::least_capability() const {
    int least = 0;
    for (const NvidiaCard& card : nvidia) {
        if (card.capability > 0 && (least == 0 || card.capability < least)) {
            least = card.capability;
        }
    }
    return least;
}

int cuda_of_driver(int driver) {
    // The first driver of a CUDA, newest first. Ones in between are left out:
    // the older answer is the one that is sure to run.
    struct Step {
        int driver;
        int cuda;
    };
    constexpr Step kSteps[] = {{580, 130}, {570, 128}, {560, 126}, {550, 124}, {535, 122}, {525, 120}};
    for (const Step& step : kSteps) {
        if (driver >= step.driver) {
            return step.cuda;
        }
    }
    return 0;
}

namespace detail {

void read_nvidia(const std::string& printed, Machine& machine) {
    std::string line;
    for (std::istringstream lines(printed); std::getline(lines, line);) {
        std::vector<std::string> cells;
        std::string              cell;
        for (std::istringstream row(line); std::getline(row, cell, ',');) {
            cells.push_back(trimmed(cell));
        }
        if (cells.size() < 5 || cells[1].rfind("GPU-", 0) != 0) {
            continue;   // a warning, or a card the driver cannot read
        }
        NvidiaCard card;
        card.name = cells[0];
        card.uuid = cells[1];
        card.pci  = cells[2];
        int major = 0;
        int minor = 0;
        if (std::sscanf(cells[3].c_str(), "%d.%d", &major, &minor) == 2) {
            card.capability = major * 10 + minor;
        }
        machine.driver = std::max(machine.driver, std::atoi(cells[4].c_str()));
        if (machine.nvidia.empty()) {
            machine.first_capability = card.capability;
        }
        machine.nvidia.push_back(std::move(card));
    }
    machine.cuda = cuda_of_driver(machine.driver);
}

void keep_shown(const std::string& setting, Machine& machine) {
    std::vector<NvidiaCard> shown;
    std::string             one;
    for (std::istringstream list(setting); std::getline(list, one, ',');) {
        one = trimmed(one);
        if (one.rfind("GPU-", 0) == 0) {
            // As much of its name as tells it from the others will do.
            const auto found = std::find_if(machine.nvidia.begin(), machine.nvidia.end(),
                                            [&one](const NvidiaCard& card) { return card.uuid.rfind(one, 0) == 0; });
            if (found != machine.nvidia.end()) {
                shown.push_back(*found);
            }
        } else if (!one.empty() && std::all_of(one.begin(), one.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) {
            const std::size_t at = std::strtoul(one.c_str(), nullptr, 10);
            if (at >= machine.nvidia.size()) {
                break;   // as CUDA reads it: what comes after one that is not there is not either
            }
            shown.push_back(machine.nvidia[at]);
        } else {
            break;
        }
    }
    machine.nvidia = std::move(shown);
}

bool gxx_will_do(const std::string& version) {
    const int major = std::atoi(version.c_str());
    return major >= 11 && major <= 15;
}

int cuda_in(const std::string& printed) {
    const std::size_t cuda = printed.find("CUDA");
    const std::size_t said = cuda == std::string::npos ? cuda : printed.find("Version:", cuda);
    if (said == std::string::npos || said - cuda > 16) {
        return 0;
    }
    int major = 0;
    int minor = 0;
    return std::sscanf(printed.c_str() + said, "Version: %d.%d", &major, &minor) == 2 ? major * 10 + minor : 0;
}

}  // namespace detail

const Machine& machine_here() {
    static const Machine here = [] {
        Machine machine;
#if defined(_WIN32)
        machine.os = "windows";
#elif defined(__APPLE__)
        machine.os = "macos";
#else
        machine.os = "linux";
#endif
#if defined(__aarch64__) || defined(__arm64__) || defined(_M_ARM64)
        machine.arch = "arm64";
#else
        machine.arch = "x64";
#endif
        // CUDA_VISIBLE_DEVICES left empty hides the cards from this program,
        // and so from what it starts.
        const char* hidden = std::getenv("CUDA_VISIBLE_DEVICES");
        if (!machine.macos() && !(hidden != nullptr && *hidden == '\0') && util::on_path("nvidia-smi")) {
            const util::Ran ran = util::run({"nvidia-smi", "--query-gpu=name,uuid,pci.bus_id,compute_cap,driver_version",
                                             "--format=csv,noheader"},
                                            {}, {}, 15);
            if (ran.started && ran.status == 0) {
                detail::read_nvidia(ran.output, machine);
                if (hidden != nullptr) {
                    detail::keep_shown(hidden, machine);
                }
            }
            if (!machine.nvidia.empty()) {
                const util::Ran plain = util::run({"nvidia-smi"}, {}, {}, 15);
                if (const int said = detail::cuda_in(plain.output); plain.status == 0 && said > 0) {
                    machine.cuda = said;
                }
            }
        }
        read_makers(machine);
        if (machine.linux() && !machine.nvidia.empty()) {
            machine.gxx = find_gxx();
            machine.cc  = util::on_path("gcc") || util::on_path("clang");
        }
        if (machine.macos()) {
            std::error_code ec;
            machine.mac_tools = std::filesystem::exists("/Library/Developer/CommandLineTools/usr/bin/clang", ec)
                             || std::filesystem::exists("/Applications/Xcode.app", ec);
        }
        return machine;
    }();
    return here;
}

}  // namespace crucible::runner
