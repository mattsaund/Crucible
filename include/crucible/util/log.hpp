// SPDX-License-Identifier: MIT
//
// Crucible's log: one file, crucible.log in the data folder, that llama.cpp's
// lines and Crucible's own go to.
//
// The run before keeps its log too, beside it. A program that froze or was
// closed is looked at after it has been started again, and by then the file
// that said why had been emptied for the new run.
#pragma once

#include <chrono>
#include <filesystem>
#include <string>
#include <string_view>

namespace crucible::log {

/// Start the log at `file`, and put the last run's in previous_file(file).
/// What was noted before this, while the program was still starting, is
/// written first. Safe to call again: a second host in one process, as the
/// tests make, goes on in the file the first one opened when it is the same.
void open(const std::filesystem::path& file);

/// Stop writing. What is noted after is kept for the next open.
void close();

/// Where the run before this one's log is kept, for the log `file`.
std::filesystem::path previous_file(const std::filesystem::path& file);

/// A line of Crucible's own. From any thread.
void note(std::string_view line);

/// A piece of llama.cpp's, which ends its own lines. `tag` is said in front
/// of it, or nothing is when the piece goes on from the one before.
void piece(std::string_view tag, std::string_view text);

/// How long the program has been running, in milliseconds.
long since_start();

/// Says so in the log when something took longer than it should have: what
/// the window's thread was held up by, so that a freeze has a name. Costs a
/// clock read when all is well. CRUCIBLE_SLOW_MS sets how long is too long,
/// for looking closer.
class Watch {
public:
    /// `what` has to outlive this: a literal, or a name kept elsewhere.
    explicit Watch(std::string_view what, std::chrono::milliseconds most = std::chrono::milliseconds(80))
        : what_(what), most_(most), began_(std::chrono::steady_clock::now()) {}
    ~Watch();

    Watch(const Watch&)            = delete;
    Watch& operator=(const Watch&) = delete;

private:
    std::string_view                      what_;
    std::chrono::milliseconds             most_;
    std::chrono::steady_clock::time_point began_;
};

}  // namespace crucible::log
