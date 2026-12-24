// SPDX-License-Identifier: MIT
//
// The runtimes on this disk: finding out what is newest, fetching it, and
// letting go of it.
//
//   runtimes/runners/smallm/0.8.3/        one version, whole
//   runtimes/runners/smallm/0.8.3/installed.json   what it is, written last
//   runtimes/runners/smallm/active        the version in use
//   runtimes/runners/smallm/latest.json   the newest one published, as last heard
//   runtimes/runners/smallm/home/         its own home, with its caches
//   runtimes/runners/uv/                  what installs the Python ones, their
//                                         Pythons, and the packages they share
//
// Each is updated by itself. A new version goes in beside the one in use and
// is used from the next model on; the old one goes once a model has come up on
// the new one, and is gone back to when none will.
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "crucible/runner/catalog.hpp"
#include "crucible/util/file_lock.hpp"

namespace crucible::runner {

/// A version of a runtime on this disk.
struct Installed {
    std::string           version;
    std::filesystem::path folder;    ///< everything of it
    std::filesystem::path program;   ///< what to run: a program, or its environment's Python
    std::uint64_t         bytes  = 0;
    bool                  proven = false;   ///< a model has come up on it
};

/// What is known of one runtime.
struct Status {
    const Runner* runner = nullptr;
    std::string   needs;            ///< why it does not run here; empty when it does
    std::string   installed;        ///< the version in use, or empty
    std::uint64_t bytes = 0;        ///< what it takes here
    std::string   latest;           ///< the newest published, as last heard
    std::uint64_t download = 0;     ///< about what a first install of it fetches
    bool          update = false;   ///< `latest` is newer than the one in use, and worth offering
    std::string   refused;          ///< a version that would start no model and was gone back from
    std::int64_t  checked_at = 0;   ///< seconds; 0 for never

    // A fetch of it: waiting its turn, under way, or the last one's end.
    bool        waiting  = false;
    bool        working  = false;
    bool        removing = false;   ///< it is being deleted
    std::string said;         ///< "Downloading"
    double      part = -1;    ///< how far that is, 0 to 1; -1 when it cannot be said
    std::string error;        ///< why the last one stopped, or the last look failed
};

std::filesystem::path runners_dir();
std::filesystem::path folder_of(std::string_view id);

/// The version of `id` in use, or nothing.
std::optional<Installed> installed(std::string_view id);

/// Every version of it on disk that is whole, the newest first.
std::vector<Installed> versions(std::string_view id);

/// Every runtime of the catalog but the two that are not fetched here,
/// llama.cpp and MLX, in its order.
std::vector<Status> statuses();
Status status(const Runner& runner);

/// Ask what the newest version of each of `ids` is, all at once, and return
/// when they have all answered. One that cannot be asked keeps what was last
/// heard, and its status says why.
void check(const std::vector<std::string>& ids, const std::function<bool()>& cancel = {});

/// True while somebody is.
bool checking();

/// Fetch the newest version of `id`, after whatever is being fetched now, and
/// after it has been deleted when it is about to be. False with `error` when it
/// does not run here or is on its way already.
bool start_install(std::string_view id, std::string& error);

/// Stop fetching it, or take it out of the line.
void cancel(std::string_view id);

/// Delete it, every version and all it kept. Not while a model runs on it.
/// Gone from the lists at once; its gigabytes go on a thread of their own.
bool remove(std::string_view id, std::string& error);

/// Say it is to be deleted, before whoever has to let go of it first has: its
/// status says so until remove() has been called, which says how it went.
void mark_removing(std::string_view id);

/// Look for newer versions of what is installed here and fetch them, one after
/// another. The daily update's: one that was asked about today is not asked
/// about again.
void update_all(const std::function<bool()>& cancel = {});

// --- the server's side ------------------------------------------------------

/// Held while a version runs: nobody deletes it from under a model, in this
/// Crucible or in another one.
std::unique_ptr<util::FileLock> hold(const Installed& version);

/// A model came up on `version`: it stays, and the ones before it go.
void worked(std::string_view id, const Installed& version);

/// `version` would not start, and has never started anything: the one before
/// it, that has, or nothing when there is none.
std::optional<Installed> before(std::string_view id, const Installed& version);

/// That one started what `version` would not: it is the one in use again, and
/// `version` is not offered any more.
void go_back(std::string_view id, const Installed& version, const Installed& to);

namespace detail {

/// A file of a release.
struct Asset {
    std::string   name;
    std::string   url;
    std::uint64_t bytes = 0;
    std::string   digest;   ///< "sha256:...", or empty
};

/// The newest version there is of a runtime.
struct Latest {
    std::string        version;
    std::vector<Asset> files;     ///< Source::Release: what to fetch for this machine
    std::string        problem;   ///< it is published, but not for this machine
};

/// "0.8.10" after "0.8.9", "b13368" after "b9000": number by number.
bool newer(std::string_view a, std::string_view b);

/// "v0.8.3" as "0.8.3".
std::string version_of_tag(std::string_view tag);

/// What of a release, as GitHub describes one, `machine` is to fetch.
Latest read_release(const Runner& runner, std::string_view release_json, const Machine& machine);

/// The version of `package` pinned in a pyproject.toml, by the name of the
/// file it links to or by "package==1.2.3". Empty when there is none.
std::string pinned_version(std::string_view pyproject, std::string_view package);

/// How far a uv install is, out of the lines it prints: "Downloading torch
/// (846.0MiB)" and " Downloaded torch".
struct UvProgress {
    std::vector<std::pair<std::string, double>> started;   ///< a package and its bytes
    double                                      done = 0;

    /// Read one line. True when it said something about the progress.
    bool   read(std::string_view line);
    double part() const;
};

/// The one install, on this thread. `say` hears each step and how far it is.
bool install(const Runner& runner, const Machine& machine, const Latest& latest, std::string& error,
             const std::function<void(const std::string&, double)>& say, const std::function<bool()>& cancel);

/// Ask for the newest version of one.
bool ask_latest(const Runner& runner, const Machine& machine, Latest& out, std::string& error,
                const std::function<bool()>& cancel);

/// Wait until nothing is being fetched. For the tests.
void settle();

}  // namespace detail

}  // namespace crucible::runner
