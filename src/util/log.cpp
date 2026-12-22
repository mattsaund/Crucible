// SPDX-License-Identifier: MIT
//
// See log.hpp.
#include "crucible/util/log.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <system_error>
#include <vector>

namespace crucible::log {
namespace {

/// Set as the program is loaded, which is as near its start as it can say.
const std::chrono::steady_clock::time_point kStarted = std::chrono::steady_clock::now();

/// Never destroyed: a thread can still have something to say as the program
/// goes.
struct Kept {
    std::mutex               mutex;
    std::ofstream            stream;
    std::filesystem::path    file;
    std::vector<std::string> waiting;   ///< noted before there was a file
};

Kept& kept() {
    static Kept* const one = new Kept;
    return *one;
}

/// The most lines kept for a log that has not been opened. A program that
/// never opens one, as `crucible --help` does not, keeps no more than this.
constexpr std::size_t kMostWaiting = 200;

void put(Kept& all, const std::string& line) {
    all.stream << "crucible | " << line << '\n';
    all.stream.flush();
}

}  // namespace

std::filesystem::path previous_file(const std::filesystem::path& file) {
    return file.parent_path() / (file.stem().string() + ".previous" + file.extension().string());
}

void open(const std::filesystem::path& file) {
    Kept&                             all = kept();
    const std::lock_guard<std::mutex> lock(all.mutex);
    if (!(all.stream.is_open() && all.file == file)) {
        all.stream.close();
        std::error_code ec;
        std::filesystem::create_directories(file.parent_path(), ec);
        std::filesystem::rename(file, previous_file(file), ec);
        // Emptied, then written at its end. stderr is reopened onto the same
        // file (ModelHost), appending, and a stream writing from an offset of
        // its own wrote over whatever stderr had added since.
        all.stream.open(file, std::ios::out | std::ios::trunc);
        all.stream.close();
        all.stream.clear();
        all.stream.open(file, std::ios::out | std::ios::app);
        all.file = file;
    }
    for (const std::string& line : all.waiting) {
        put(all, line);
    }
    all.waiting.clear();
}

void close() {
    Kept&                             all = kept();
    const std::lock_guard<std::mutex> lock(all.mutex);
    all.stream.close();
    all.stream.clear();
    all.file.clear();
}

void note(std::string_view line) {
    Kept&                             all = kept();
    const std::lock_guard<std::mutex> lock(all.mutex);
    if (all.stream.is_open()) {
        put(all, std::string(line));
    } else if (all.waiting.size() < kMostWaiting) {
        all.waiting.emplace_back(line);
    }
}

void piece(std::string_view tag, std::string_view text) {
    Kept&                             all = kept();
    const std::lock_guard<std::mutex> lock(all.mutex);
    if (!all.stream.is_open()) {
        return;
    }
    if (!tag.empty()) {
        all.stream << tag << " | ";
    }
    all.stream << text;
    all.stream.flush();
}

long since_start() {
    return static_cast<long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - kStarted).count());
}

namespace {

/// CRUCIBLE_SLOW_MS: what counts as slow, for looking closer than a person
/// would notice. Negative when it is not set.
long slow_from_environment() {
    static const long most = [] {
        const char* set = std::getenv("CRUCIBLE_SLOW_MS");
        return set != nullptr && *set != '\0' ? std::strtol(set, nullptr, 10) : -1L;
    }();
    return most;
}

}  // namespace

Watch::~Watch() {
    const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began_);
    const long most = slow_from_environment();
    if (took < (most >= 0 ? std::chrono::milliseconds(most) : most_)) {
        return;
    }
    try {
        note("slow: " + std::string(what_) + " held the window for " + std::to_string(took.count()) + " ms");
    } catch (...) {
        // Nothing to say it with. Never out of a destructor.
    }
}

}  // namespace crucible::log
