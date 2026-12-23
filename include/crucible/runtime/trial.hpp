// SPDX-License-Identifier: MIT
//
// Whether a runtime fetched for this Crucible works on this machine.
//
// A runtime is the program itself, built with one llama.cpp, and a newer one
// can arrive and be chosen on its own (see runtime/llama_versions.hpp). One
// that takes the program down as it starts, or as a model loads on a card
// nobody tried it on, would do so at every start, with no window left to
// choose another in. So what is about to be tried on it is written down first
// and crossed out after. A start that finds it still there knows that the one
// before ended in the middle of it, and runs on the runtime before instead.
//
// One that a model has answered on is given a second chance: a driver that
// fell over once is not a runtime that does not work.
//
// Files in the runtime's folder, runtimes/core/<version>/<tag>/:
//   trying.<pid>   what that process is in the middle of
//   works          a model has answered on it
//   strikes        starts in a row that ended in the middle, of one that works
// and in runtimes/core/<version>/, `stopped`: the ones given up on, a line
// each, the tag and what it stopped in. The daily update passes over those.
//
// The launcher reads and writes these as well (src/launcher/launcher.cpp), so
// nothing of llama.cpp's here, and no JSON.
#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace crucible::trial {

/// Set by the launcher to the folder of the runtime it loads, when that is a
/// fetched one. The one the installer brought is not on trial: there is
/// nothing to go back to.
inline constexpr const char* kFolder = "CRUCIBLE_RUNTIME_TRIAL";

// --- a runtime's folder, which the launcher asks about ----------------------

/// Write down that process `pid` (0 for this one) is about to try `what` on
/// the runtime in `core`: "starting", "loading model.gguf".
void begin(const std::filesystem::path& core, std::string_view what, unsigned long pid = 0);

/// It is over, whatever came of it.
void end(const std::filesystem::path& core, unsigned long pid = 0);

/// Whether the next start may run on it. False once a start on it ended in
/// the middle of something, `what`: at once for one no model has answered on,
/// and the second time running for one that has worked.
bool may_run(const std::filesystem::path& core, std::string& what);

/// `tag` stopped the program in the middle of `what`, and is not to be chosen
/// again unasked. `cores` is runtimes/core/<version>.
void give_up(const std::filesystem::path& cores, std::string_view tag, std::string_view what);

/// What `tag` was given up on for, or empty.
std::string given_up(const std::filesystem::path& cores, std::string_view tag);

/// Somebody chose `tag` by hand: it gets another chance.
void forgive(const std::filesystem::path& cores, std::string_view tag);

// --- the runtime this program is --------------------------------------------

/// Whether there is nothing left to find out about it: it is the one the
/// installer brought, or a model has answered on it.
bool settled();

/// A model has answered on it.
void worked();

/// The start the launcher wrote down is over.
void started();

/// Something that may take the program with it, while this is alive. Nothing
/// at all on the runtime the installer brought.
class Step {
public:
    explicit Step(std::string_view what);
    ~Step();
    Step(const Step&)            = delete;
    Step& operator=(const Step&) = delete;
};

}  // namespace crucible::trial
