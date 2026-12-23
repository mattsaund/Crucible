// SPDX-License-Identifier: MIT
//
// See trial.hpp.
#include "crucible/runtime/trial.hpp"

#include <atomic>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <system_error>
#include <vector>

#if defined(_WIN32)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <cerrno>
#  include <signal.h>
#  include <unistd.h>
#endif

namespace crucible::trial {
namespace {

constexpr std::string_view kTrying = "trying.";

unsigned long own_pid() {
#if defined(_WIN32)
    return GetCurrentProcessId();
#else
    return static_cast<unsigned long>(getpid());
#endif
}

/// Whether another process of that number is running.
bool running(unsigned long pid) {
#if defined(_WIN32)
    HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (process == nullptr) {
        return GetLastError() == ERROR_ACCESS_DENIED;
    }
    const bool alive = WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
    CloseHandle(process);
    return alive;
#else
    return kill(static_cast<pid_t>(pid), 0) == 0 || errno == EPERM;
#endif
}

std::string first_line(const std::filesystem::path& file) {
    std::ifstream in(file);
    std::string   line;
    std::getline(in, line);
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
        line.pop_back();
    }
    return line;
}

std::filesystem::path note(const std::filesystem::path& core, unsigned long pid) {
    return core / (std::string(kTrying) + std::to_string(pid == 0 ? own_pid() : pid));
}

/// One line of text, whatever a file was named.
std::string one_line(std::string_view text) {
    std::string out(text);
    for (char& c : out) {
        c = c == '\n' || c == '\r' ? ' ' : c;
    }
    return out;
}

/// The lines of `stopped`, without `tag`'s.
std::vector<std::string> others(const std::filesystem::path& cores, std::string_view tag) {
    std::vector<std::string> lines;
    std::ifstream            in(cores / "stopped");
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.substr(0, line.find(' ')) != tag) {
            lines.push_back(line);
        }
    }
    return lines;
}

void keep(const std::filesystem::path& cores, const std::vector<std::string>& lines) {
    std::error_code ec;
    if (lines.empty()) {
        std::filesystem::remove(cores / "stopped", ec);
        return;
    }
    std::ofstream out(cores / "stopped", std::ios::trunc);
    for (const std::string& line : lines) {
        out << line << '\n';
    }
}

/// The runtime this program is, when it was fetched: what the launcher said.
struct Here {
    std::filesystem::path core;
    std::atomic<bool>     settled{true};
    std::mutex            mutex;
    int                   steps   = 0;
    bool                  strikes = false;   ///< there may be some to take back
};

Here& here() {
    // Never destroyed: a step on a worker's thread may outlive main().
    static Here* const one = [] {
        auto* made = new Here();
        if (const char* folder = std::getenv(kFolder); folder != nullptr && *folder != '\0') {
            std::error_code ec;
            made->core    = folder;
            made->settled = std::filesystem::exists(made->core / "works", ec);
            made->strikes = std::filesystem::exists(made->core / "strikes", ec);
        }
        return made;
    }();
    return *one;
}

}  // namespace

void begin(const std::filesystem::path& core, std::string_view what, unsigned long pid) {
    std::ofstream(note(core, pid), std::ios::trunc) << one_line(what) << '\n';
}

void end(const std::filesystem::path& core, unsigned long pid) {
    std::error_code ec;
    std::filesystem::remove(note(core, pid), ec);
}

bool may_run(const std::filesystem::path& core, std::string& what) {
    std::error_code                    ec;
    std::vector<std::filesystem::path> left;
    for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(core, ec)) {
        const std::string name = entry.path().filename().string();
        if (name.compare(0, kTrying.size(), kTrying) != 0) {
            continue;
        }
        // Another Crucible on it, in the middle of something now, is not one
        // that ended. This process's own number is from before a restart of
        // the machine: it has written nothing yet.
        const unsigned long pid = std::strtoul(name.c_str() + kTrying.size(), nullptr, 10);
        if (pid == own_pid() || !running(pid)) {
            left.push_back(entry.path());
        }
    }
    if (left.empty()) {
        return true;
    }
    what = first_line(left.front());
    for (const std::filesystem::path& file : left) {
        std::filesystem::remove(file, ec);
    }
    const long before = std::strtol(first_line(core / "strikes").c_str(), nullptr, 10);
    if (std::filesystem::exists(core / "works", ec) && before < 1) {
        std::ofstream(core / "strikes", std::ios::trunc) << before + 1 << '\n';
        return true;
    }
    std::filesystem::remove(core / "strikes", ec);
    return false;
}

void give_up(const std::filesystem::path& cores, std::string_view tag, std::string_view what) {
    std::vector<std::string> lines = others(cores, tag);
    lines.push_back(std::string(tag) + " " + one_line(what));
    keep(cores, lines);
}

std::string given_up(const std::filesystem::path& cores, std::string_view tag) {
    std::ifstream in(cores / "stopped");
    for (std::string line; std::getline(in, line);) {
        if (const std::size_t space = line.find(' '); space != std::string::npos && line.substr(0, space) == tag) {
            return line.substr(space + 1);
        }
    }
    return {};
}

void forgive(const std::filesystem::path& cores, std::string_view tag) {
    if (!given_up(cores, tag).empty()) {
        keep(cores, others(cores, tag));
    }
}

bool settled() { return here().settled; }

void worked() {
    Here& mine = here();
    if (!mine.settled.exchange(true)) {
        std::ofstream(mine.core / "works", std::ios::trunc) << '\n';
    }
}

void started() {
    Here& mine = here();
    if (mine.core.empty()) {
        return;
    }
    // Unless a step is under way already, which has written its own over it.
    const std::lock_guard<std::mutex> lock(mine.mutex);
    if (mine.steps == 0) {
        end(mine.core);
    }
}

Step::Step(std::string_view what) {
    Here& mine = here();
    if (mine.core.empty()) {
        return;
    }
    const std::lock_guard<std::mutex> lock(mine.mutex);
    if (mine.steps++ == 0) {
        begin(mine.core, what);
    }
}

Step::~Step() {
    Here& mine = here();
    if (mine.core.empty()) {
        return;
    }
    const std::lock_guard<std::mutex> lock(mine.mutex);
    if (--mine.steps > 0) {
        return;
    }
    end(mine.core);
    // Got through what an earlier start did not.
    if (mine.strikes) {
        std::error_code ec;
        std::filesystem::remove(mine.core / "strikes", ec);
        mine.strikes = false;
    }
}

}  // namespace crucible::trial
