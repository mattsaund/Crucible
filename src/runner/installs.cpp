// SPDX-License-Identifier: MIT
#include "crucible/runner/installs.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <system_error>
#include <thread>
#include <utility>

#include <nlohmann/json.hpp>

#include "crucible/config/paths.hpp"
#include "crucible/util/format.hpp"
#include "crucible/util/http.hpp"
#include "crucible/util/log.hpp"
#include "crucible/util/platform.hpp"
#include "crucible/util/sha256.hpp"
#include "crucible/util/subprocess.hpp"

#if defined(_WIN32)
#  include <process.h>
#else
#  include <unistd.h>
#endif

namespace crucible::runner {
namespace {

using json    = nlohmann::json;
namespace fs  = std::filesystem;
using Stop    = std::function<bool()>;
using Say     = std::function<void(const std::string&, double)>;

constexpr const char* kStopped = "stopped";

std::int64_t now_seconds() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

bool said_stop(const Stop& stop) { return stop && stop(); }

std::string first_line(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    std::string   line;
    std::getline(in, line);
    while (!line.empty() && std::isspace(static_cast<unsigned char>(line.back())) != 0) {
        line.pop_back();
    }
    return line;
}

json read_json(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return in ? json::parse(in, nullptr, /*allow_exceptions=*/false) : json();
}

void write_json(const fs::path& file, const json& value) {
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    std::string why;
    if (!util::write_file_atomically(file, value.dump(2) + "\n", why)) {
        log::note("runtimes: " + file.string() + " was not written: " + why);
    }
}

std::uint64_t size_of(const fs::path& folder) {
    std::uint64_t   total = 0;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(folder, fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec)) {
        std::error_code each;
        if (it->is_regular_file(each) && !it->is_symlink(each)) {
            const std::uintmax_t size = it->file_size(each);
            total += each ? 0 : size;
        }
    }
    return total;
}

// --- where things are published -------------------------------------------------

struct Places {
    std::string api     = "https://api.github.com";
    std::string code    = "https://codeload.github.com";
    std::string raw     = "https://raw.githubusercontent.com";
    std::string pypi    = "https://pypi.org/pypi";
};

/// The real ones, or a folder laid out like them: what the tests, and trying
/// a runtime before it is published, use.
Places places() {
    if (const char* other = std::getenv("CRUCIBLE_RUNNERS_URL"); other != nullptr && *other != '\0') {
        const std::string base = other;
        return {base + "/api", base + "/code", base + "/raw", base + "/pypi"};
    }
    return {};
}

/// What is at `url`.
bool read_url(const std::string& url, std::string& body, std::string& error, const Stop& stop) {
    if (url.rfind("file://", 0) == 0) {
        std::ifstream in(fs::path(url.substr(7)), std::ios::binary);
        if (!in) {
            error = "nothing at " + url;
            return false;
        }
        body.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        return true;
    }
    util::http::Request request;
    request.url             = url;
    request.timeout_seconds = 30;
    if (url.find("api.github.com") != std::string::npos) {
        request.headers = {{"Accept", "application/vnd.github+json"}};
    }
    util::http::Response response = util::http::send(request, stop);
    if (response.ok()) {
        body = std::move(response.body);
        return true;
    }
    if (said_stop(stop)) {
        error = kStopped;
    } else if (response.header("x-ratelimit-remaining") == "0") {
        // Sixty questions an hour from one address, whoever asks them.
        error = "GitHub answers no more questions this hour. Try again in a while";
    } else {
        error = util::http::host_of(url) + " did not answer: " + response.reason();
    }
    return false;
}

bool fetch(const std::string& url, const fs::path& to, std::string& error, const Stop& stop,
           const std::function<void(std::uint64_t)>& arrived = {}) {
    if (url.rfind("file://", 0) == 0) {
        std::error_code ec;
        fs::copy_file(fs::path(url.substr(7)), to, fs::copy_options::overwrite_existing, ec);
        if (ec) {
            error = "nothing at " + url;
        }
        return !ec;
    }
    // Hours, for a connection that is slow and not stuck: Stop is there.
    if (util::http::download(url, to, 6 * 3600, error, stop, arrived)) {
        return true;
    }
    error = said_stop(stop) ? std::string(kStopped) : "the download failed: " + error;
    return false;
}

// --- unpacking --------------------------------------------------------------------

bool ends(std::string_view text, std::string_view with) {
    return text.size() >= with.size() && text.substr(text.size() - with.size()) == with;
}

bool is_archive(std::string_view name) {
    return ends(name, ".tar.gz") || ends(name, ".tgz") || ends(name, ".tar.zst") || ends(name, ".zip");
}

/// tar, which on Windows is the one that comes with it and reads zips too:
/// one brought by Git may be first on PATH, and does not.
std::string tar_program() {
#if defined(_WIN32)
    if (const char* root = std::getenv("SystemRoot"); root != nullptr) {
        const fs::path own = fs::path(root) / "System32" / "tar.exe";
        std::error_code ec;
        if (fs::exists(own, ec)) {
            return own.string();
        }
    }
#endif
    return "tar";
}

bool unpack(const fs::path& archive, const fs::path& into, bool without_top, std::string& error, const Stop& stop) {
    std::vector<std::string> argv{tar_program(), "-xf", archive.string(), "-C", into.string()};
    if (without_top) {
        argv.push_back("--strip-components=1");
    }
    const util::Ran ran = util::run(argv, {}, {}, 3600, stop, 16 << 10);
    if (ran.started && ran.status == 0) {
        return true;
    }
    if (ran.stopped || said_stop(stop)) {
        error = kStopped;
    } else {
        const std::string said = ran.started ? ran.output : ran.error;
        error = archive.filename().string() + " could not be unpacked" + (said.empty() ? "" : ": " + said.substr(0, 300));
    }
    return false;
}

std::string on_this_system(std::string_view program) {
#if defined(_WIN32)
    return std::string(program) + ".exe";
#else
    return std::string(program);
#endif
}

/// The program called `name` anywhere in `folder`, the least deep one.
fs::path find_program(const fs::path& folder, const std::string& name) {
    fs::path        found;
    int             depth = 0;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code each;
        if (it->path().filename() == name && !it->is_directory(each) && (found.empty() || it.depth() < depth)) {
            found = it->path();
            depth = it.depth();
        }
    }
    return found;
}

void make_runnable(const fs::path& program) {
    std::error_code ec;
    fs::permissions(program, fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec,
                    fs::perm_options::add, ec);
}

// --- a version on disk ----------------------------------------------------------------

constexpr const char* kRecord     = "installed.json";
constexpr const char* kUnfinished = "installing";
constexpr const char* kWorked     = "worked";
constexpr const char* kRunning    = ".running-";

std::optional<Installed> read_version(const fs::path& folder) {
    const json said = read_json(folder / kRecord);
    if (!said.is_object()) {
        return std::nullopt;
    }
    Installed out;
    out.version = said.value("version", std::string());
    out.folder  = folder;
    out.program = folder / fs::path(said.value("program", std::string()));
    out.bytes   = said.value("bytes", std::uint64_t{0});
    std::error_code ec;
    out.proven = fs::exists(folder / kWorked, ec);
    // Its program deleted by hand, or by a scanner that did not like it.
    return out.version.empty() || !fs::exists(out.program, ec) ? std::nullopt : std::optional<Installed>(std::move(out));
}

bool in_use(const fs::path& version) {
    std::error_code ec;
    for (fs::directory_iterator it(version, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().filename().string().rfind(kRunning, 0) == 0) {
            if (const util::FileLock free(it->path()); !free) {
                return true;
            }
        }
    }
    return false;
}

/// Delete a folder whole or not at all: moved aside first, which Windows
/// refuses while anything in it is open.
bool let_go(const fs::path& folder) {
    std::error_code ec;
    if (!fs::exists(folder, ec)) {
        return true;
    }
    const fs::path aside = folder.parent_path() / ("." + folder.filename().string() + "-going");
    fs::remove_all(aside, ec);
    ec.clear();
    fs::rename(folder, aside, ec);
    if (ec) {
        log::note("runtimes: " + folder.string() + " stays: " + ec.message());
        return false;
    }
    fs::remove_all(aside, ec);
    return true;
}

// --- uv ---------------------------------------------------------------------------------

/// What uv is told, whatever the user has set for a uv of their own but for
/// where packages come from: a company may have a mirror.
std::vector<std::string> uv_environment() {
    const fs::path at = folder_of("uv");
    return {"UV_CACHE_DIR=" + (at / "cache").string(),
            "UV_PYTHON_INSTALL_DIR=" + (at / "python").string(),
            "UV_NO_CONFIG=1",
            "UV_PYTHON_PREFERENCE=only-managed",
            "UV_PYTHON_DOWNLOADS=automatic",
            "UV_NO_PROGRESS=1",
            "UV_HTTP_TIMEOUT=300"};
}

fs::path python_of(const fs::path& environment) {
#if defined(_WIN32)
    return environment / "Scripts" / "python.exe";
#else
    return environment / "bin" / "python";
#endif
}

/// The packages in an environment, "torch" and "2.11.0", by the folders pip
/// and uv leave for them.
std::set<std::pair<std::string, std::string>> packages_in(const fs::path& environment) {
    std::set<std::pair<std::string, std::string>> out;
    const auto read = [&out](const fs::path& site) {
        std::error_code ec;
        for (fs::directory_iterator it(site, ec), end; !ec && it != end; it.increment(ec)) {
            const std::string name = it->path().filename().string();
            const std::size_t dash = name.find('-');
            if (ends(name, ".dist-info") && dash != std::string::npos) {
                out.emplace(name.substr(0, dash), name.substr(dash + 1, name.size() - dash - 1 - 10));
            }
        }
    };
    read(environment / "Lib" / "site-packages");
    std::error_code ec;
    for (fs::directory_iterator it(environment / "lib", ec), end; !ec && it != end; it.increment(ec)) {
        read(it->path() / "site-packages");
    }
    return out;
}

/// Held along with fetching.lock, which alone cannot tell this Crucible from
/// another one: a fetch here waits for a clean here. Never destroyed: see State.
std::timed_mutex& fetching() {
    static auto* one = new std::timed_mutex();
    return *one;
}

/// Let uv's cache go of the packages in `had` that no environment here has any
/// more. The cache is kept for the next version, which mostly has the same,
/// and all of it goes, with uv and its Pythons, once nothing here is Python.
void clean_packages(const std::set<std::pair<std::string, std::string>>& had, const Stop& stop) {
    if (had.empty()) {
        return;
    }
    std::set<std::pair<std::string, std::string>> kept;
    for (const Runner& other : catalog()) {
        if (other.source == Source::Packages) {
            for (const Installed& one : versions(other.id)) {
                const auto packages = packages_in(one.folder / "env");
                kept.insert(packages.begin(), packages.end());
            }
        }
    }
    // One being fetched is using it: it stays, for that one to have.
    const std::unique_lock<std::timed_mutex> ours(fetching(), std::try_to_lock);
    if (!ours) {
        return;
    }
    const util::FileLock only(runners_dir() / "fetching.lock");
    if (!only) {
        return;
    }
    if (kept.empty()) {
        let_go(folder_of("uv"));
        return;
    }
    const std::optional<Installed> tool = installed("uv");
    if (!tool) {
        return;
    }
    std::vector<std::string> argv{tool->program.string(), "cache", "clean"};
    for (const auto& package : had) {
        if (kept.count(package) == 0) {
            argv.push_back(package.first);
        }
    }
    if (argv.size() > 3) {
        util::run(argv, {}, uv_environment(), 600, stop, 16 << 10);
    }
}

// --- the state of the background --------------------------------------------------------

struct Note {
    std::string said;
    double      part = -1;
    std::string error;
};

/// Never destroyed: the thread may outlive everything else at exit, and must
/// not find this gone.
struct State {
    std::mutex                               mutex;
    std::condition_variable                  idle;
    std::deque<std::string>                  line;       ///< waiting their turn
    std::string                              working;    ///< the one under way
    bool                                     running = false;   ///< a thread is at it
    std::atomic<bool>                        stop{false};       ///< the one under way is to stop
    int                                      checking = 0;      ///< looks under way
    std::set<std::string, std::less<>>       removing;   ///< to be deleted, or being
    std::set<std::string, std::less<>>       again;      ///< of those, the ones to be installed once they are gone
    int                                      deleting = 0;   ///< threads at it
    std::map<std::string, Note, std::less<>> notes;
};
State& state() {
    static State* one = new State();
    return *one;
}

void note(std::string_view id, Note what) {
    State&                            s = state();
    const std::lock_guard<std::mutex> lock(s.mutex);
    s.notes[std::string(id)] = std::move(what);
}

/// Delete what was moved to `aside`, and what of uv's cache only it had, on a
/// thread of its own: a Python runtime is sixty thousand files.
void delete_later(fs::path aside, std::set<std::pair<std::string, std::string>> had) {
    {
        const std::lock_guard<std::mutex> lock(state().mutex);
        ++state().deleting;
    }
    std::thread([aside = std::move(aside), had = std::move(had)] {
        std::error_code ignored;
        fs::remove_all(aside, ignored);
        clean_packages(had, {});
        const std::lock_guard<std::mutex> lock(state().mutex);
        --state().deleting;
        state().idle.notify_all();
    }).detach();
}

/// Delete one version. False when it is in use, or will not be moved.
bool delete_version(const Runner& runner, const Installed& version) {
    if (in_use(version.folder)) {
        return false;
    }
    std::set<std::pair<std::string, std::string>> had;
    if (runner.source == Source::Packages) {
        had = packages_in(version.folder / "env");
    }
    const fs::path  aside = version.folder.parent_path() / ("." + version.version + "-going");
    std::error_code ec;
    fs::remove_all(aside, ec);
    ec.clear();
    fs::rename(version.folder, aside, ec);
    if (ec) {
        log::note("runtimes: " + version.folder.string() + " stays: " + ec.message());
        return false;
    }
    delete_later(aside, std::move(had));
    return true;
}

// --- what was last heard ---------------------------------------------------------------

json to_json(const detail::Latest& latest) {
    json files = json::array();
    for (const detail::Asset& file : latest.files) {
        files.push_back({{"name", file.name}, {"url", file.url}, {"bytes", file.bytes}, {"digest", file.digest}});
    }
    return {{"version", latest.version}, {"files", std::move(files)}, {"problem", latest.problem},
            {"checked_at", now_seconds()}};
}

struct Heard {
    std::string   version;
    std::string   problem;
    std::uint64_t bytes      = 0;
    std::int64_t  checked_at = 0;
};

Heard last_heard(std::string_view id) {
    Heard      out;
    const json said = read_json(folder_of(id) / "latest.json");
    if (!said.is_object()) {
        return out;
    }
    out.version    = said.value("version", std::string());
    out.problem    = said.value("problem", std::string());
    out.checked_at = said.value("checked_at", std::int64_t{0});
    if (const auto files = said.find("files"); files != said.end() && files->is_array()) {
        for (const json& file : *files) {
            out.bytes += file.value("bytes", std::uint64_t{0});
        }
    }
    return out;
}

/// The version that was gone back from, or empty.
std::string refused(std::string_view id) {
    const json said = read_json(folder_of(id) / "refused.json");
    return said.is_object() ? said.value("version", std::string()) : std::string();
}

/// Bring the newest version of `id` here and make it the one in use.
bool bring(std::string_view id, std::string& error) {
    const Runner* runner = find(id);
    if (runner == nullptr) {
        error = "no such runtime";
        return false;
    }
    State&     s    = state();
    const Stop stop = [&s] { return s.stop.load(); };
    const Say  say  = [&id](const std::string& what, double part) { note(id, {what, part, {}}); };
    // What was deleted a moment ago may still be leaving uv's cache.
    std::unique_lock<std::timed_mutex> ours(fetching(), std::try_to_lock);
    if (!ours) {
        say("Waiting", -1);
    }
    while (!ours && !ours.try_lock_for(std::chrono::milliseconds(100))) {
        if (stop()) {
            error = kStopped;
            return false;
        }
    }
    // The window and cruciblecli may both be open, and both look.
    const util::FileLock only(runners_dir() / "fetching.lock");
    if (!only) {
        error = "another Crucible is fetching a runtime";
        return false;
    }
    // What a fetch that was cut off left behind: this one has the lock, so
    // it is nobody else's work.
    std::error_code ec;
    for (fs::directory_iterator it(folder_of(id), ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code each;
        if (fs::exists(it->path() / kUnfinished, each)) {
            fs::remove_all(it->path(), each);
        }
    }
    for (const fs::path& where : {runners_dir(), folder_of(id)}) {
        for (fs::directory_iterator it(where, ec), end; !ec && it != end; it.increment(ec)) {
            const std::string name = it->path().filename().string();
            bool              busy = false;
            {
                const std::lock_guard<std::mutex> lock(s.mutex);
                busy = s.deleting > 0;
            }
            if (!busy && name.front() == '.' && ends(name, "-going")) {
                std::error_code each;
                fs::remove_all(it->path(), each);
            }
        }
        ec.clear();
    }
    say("Looking", -1);
    detail::Latest latest;
    if (!detail::ask_latest(*runner, machine_here(), latest, error, stop)) {
        return false;
    }
    write_json(folder_of(id) / "latest.json", to_json(latest));
    if (!latest.problem.empty()) {
        error = latest.problem;
        return false;
    }
    if (!detail::install(*runner, machine_here(), latest, error, say, stop)) {
        return false;
    }
    std::ofstream(folder_of(id) / "active", std::ios::binary | std::ios::trunc) << latest.version << '\n';
    fs::remove(folder_of(id) / "refused.json", ec);
    log::note("runtimes: " + std::string(runner->name) + " " + latest.version + " installed");
    return true;
}

void work() {
    State& s = state();
    for (;;) {
        std::string id;
        {
            const std::lock_guard<std::mutex> lock(s.mutex);
            if (s.line.empty()) {
                s.running = false;
                s.idle.notify_all();
                return;
            }
            id = s.line.front();
            s.line.pop_front();
            s.working = id;
            s.stop.store(false);
            s.notes[id] = {};
        }
        std::string error;
        const bool  ok = bring(id, error);
        if (!ok && error != kStopped) {
            log::note("runtimes: " + id + " was not installed: " + error);
        }
        const std::lock_guard<std::mutex> lock(s.mutex);
        s.working.clear();
        s.notes[id] = {{}, -1, ok || error == kStopped ? std::string() : error};
    }
}

}  // namespace

fs::path runners_dir() { return paths::runtimes_dir() / "runners"; }

fs::path folder_of(std::string_view id) { return runners_dir() / std::string(id); }

std::vector<Installed> versions(std::string_view id) {
    std::vector<Installed> out;
    std::error_code        ec;
    for (fs::directory_iterator it(folder_of(id), ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code each;
        if (it->is_directory(each) && it->path().filename().string().front() != '.') {
            if (std::optional<Installed> one = read_version(it->path())) {
                out.push_back(std::move(*one));
            }
        }
    }
    std::sort(out.begin(), out.end(),
              [](const Installed& a, const Installed& b) { return detail::newer(a.version, b.version); });
    return out;
}

std::optional<Installed> installed(std::string_view id) {
    const std::string active = first_line(folder_of(id) / "active");
    if (!active.empty()) {
        if (std::optional<Installed> one = read_version(folder_of(id) / active)) {
            return one;
        }
    }
    // Nothing named, or what was named is gone: the newest that is here.
    std::vector<Installed> all = versions(id);
    return all.empty() ? std::nullopt : std::optional<Installed>(std::move(all.front()));
}

Status status(const Runner& runner) {
    Status out;
    out.runner     = &runner;
    const std::string lacks = runner.needs != nullptr ? runner.needs(machine_here()) : std::string();
    out.needs               = lacks;
    out.download            = runner.download;
    const Heard last = last_heard(runner.id);
    out.latest     = last.version;
    out.checked_at = last.checked_at;
    if (out.needs.empty() && !last.problem.empty()) {
        out.needs = last.problem;
    }
    if (last.bytes > 0) {
        out.download = last.bytes;
    }
    for (const Installed& one : versions(runner.id)) {
        out.bytes += one.bytes;
    }
    if (const std::optional<Installed> here = installed(runner.id)) {
        out.installed = here->version;
        out.needs     = lacks;   // whatever was wrong with the newest one, this one is here
        const std::string gone_back_from = refused(runner.id);
        if (!last.version.empty() && last.problem.empty() && detail::newer(last.version, here->version)) {
            out.update  = last.version != gone_back_from;
            out.refused = last.version == gone_back_from ? gone_back_from : std::string();
        }
    }
    State&                            s = state();
    const std::lock_guard<std::mutex> lock(s.mutex);
    out.working  = s.working == runner.id;
    out.removing = s.removing.count(runner.id) != 0;
    out.waiting  = s.again.count(runner.id) != 0
               || std::find(s.line.begin(), s.line.end(), runner.id) != s.line.end();
    if (const auto found = s.notes.find(runner.id); found != s.notes.end()) {
        out.said  = found->second.said;
        out.part  = found->second.part;
        out.error = found->second.error;
    }
    return out;
}

std::vector<Status> statuses() {
    std::vector<Status> out;
    for (const Runner& runner : catalog()) {
        if (runner.source == Source::Release || runner.source == Source::Packages) {
            out.push_back(status(runner));
        }
    }
    return out;
}

void check(const std::vector<std::string>& ids, const Stop& stop) {
    State& s = state();
    {
        const std::lock_guard<std::mutex> lock(s.mutex);
        ++s.checking;
    }
    const auto ask = [&s, &stop](const Runner& runner) {
        const std::string id(runner.id);
        detail::Latest    latest;
        std::string       error;
        const bool        ok = detail::ask_latest(runner, machine_here(), latest, error, stop);
        if (ok) {
            write_json(folder_of(id) / "latest.json", to_json(latest));
        }
        const std::lock_guard<std::mutex> lock(s.mutex);
        if (s.working != id) {
            s.notes[id] = {{}, -1, ok || error == kStopped ? std::string() : error};
        }
    };
    // Side by side: each is a second of waiting for somebody else's server.
    std::vector<std::thread> asking;
    for (const std::string& id : ids) {
        const Runner* runner = find(id);
        if (runner != nullptr && !said_stop(stop)
            && (runner->source == Source::Release || runner->source == Source::Packages)
            && (runner->needs == nullptr || runner->needs(machine_here()).empty())) {
            asking.emplace_back(ask, std::cref(*runner));
        }
    }
    for (std::thread& one : asking) {
        one.join();
    }
    const std::lock_guard<std::mutex> lock(s.mutex);
    --s.checking;
    s.idle.notify_all();
}

bool checking() {
    const std::lock_guard<std::mutex> lock(state().mutex);
    return state().checking > 0;
}

bool start_install(std::string_view id, std::string& error) {
    const Runner* runner = find(id);
    if (runner == nullptr || (runner->source != Source::Release && runner->source != Source::Packages)) {
        error = "no runtime called \"" + std::string(id) + "\" is fetched here";
        return false;
    }
    if (const std::string needs = runner->needs != nullptr ? runner->needs(machine_here()) : std::string();
        !needs.empty()) {
        error = needs;
        return false;
    }
    if (!util::http::available(error)) {
        return false;
    }
    State&                            s = state();
    const std::lock_guard<std::mutex> lock(s.mutex);
    if (s.working == id || std::find(s.line.begin(), s.line.end(), id) != s.line.end()) {
        error = std::string(runner->name) + " is on its way";
        return false;
    }
    if (s.removing.count(id) != 0) {
        s.again.emplace(id);   // now it would be found here, and then deleted
        return true;
    }
    s.notes.erase(std::string(id));
    s.line.emplace_back(id);
    if (!s.running) {
        s.running = true;
        // Detached: nothing it touches can go before it does, and closing the
        // window ends its downloads and its programs.
        std::thread(work).detach();
    }
    return true;
}

void cancel(std::string_view id) {
    State&                            s = state();
    const std::lock_guard<std::mutex> lock(s.mutex);
    s.line.erase(std::remove(s.line.begin(), s.line.end(), id), s.line.end());
    s.again.erase(std::string(id));
    if (s.working == id) {
        s.stop.store(true);
    }
}

void mark_removing(std::string_view id) {
    State&                            s = state();
    const std::lock_guard<std::mutex> lock(s.mutex);
    s.removing.emplace(id);
    s.again.erase(std::string(id));   // whatever was asked for last is what is meant
    s.notes.erase(std::string(id));
}

bool remove(std::string_view id, std::string& error) {
    State&        s      = state();
    const Runner* runner = find(id);
    const auto    ended  = [&](std::string why) {
        bool again = false;
        {
            const std::lock_guard<std::mutex> lock(s.mutex);
            s.removing.erase(std::string(id));
            again = s.again.erase(std::string(id)) != 0;
            if (!why.empty()) {
                s.notes[std::string(id)] = {{}, -1, why};
            }
        }
        if (std::string refused; again && !start_install(id, refused)) {
            note(id, {{}, -1, refused});
        }
        error = std::move(why);
        return error.empty();
    };
    if (runner == nullptr) {
        return ended("no such runtime");
    }
    bool working = false;
    {
        const std::lock_guard<std::mutex> lock(s.mutex);
        s.line.erase(std::remove(s.line.begin(), s.line.end(), id), s.line.end());
        s.notes.erase(std::string(id));
        working = s.working == id;
    }
    if (working) {
        return ended(std::string(runner->name) + " is being installed");
    }
    const std::vector<Installed> here = versions(id);
    for (const Installed& one : here) {
        if (in_use(one.folder)) {
            return ended(std::string(runner->name) + " is running a model");
        }
    }
    // Moved aside whole, which is done at once, and deleted after: a Python
    // one is sixty thousand files. Refused on Windows while any is open.
    const json                                    heard = read_json(folder_of(id) / "latest.json");
    std::set<std::pair<std::string, std::string>> had;
    if (runner->source == Source::Packages) {
        for (const Installed& one : here) {
            const auto packages = packages_in(one.folder / "env");
            had.insert(packages.begin(), packages.end());
        }
    }
    const fs::path  aside = runners_dir() / ("." + std::string(id) + "-going");
    std::error_code ec;
    fs::remove_all(aside, ec);
    ec.clear();
    fs::rename(folder_of(id), aside, ec);
    if (ec && fs::exists(folder_of(id))) {
        return ended(folder_of(id).string() + " could not be deleted: " + ec.message());
    }
    if (heard.is_object()) {
        write_json(folder_of(id) / "latest.json", heard);   // its newest version is still that
    }
    log::note("runtimes: " + std::string(runner->name) + " deleted");
    delete_later(aside, std::move(had));
    return ended({});
}

void update_all(const Stop& stop) {
    // Crucible asks for this at every start, and once a day is enough. A
    // little less than a day, so that one opened every morning asks then.
    constexpr std::int64_t   kGoodFor = std::int64_t{20} * 60 * 60;
    std::vector<std::string> here;
    std::vector<std::string> ask;
    for (const Status& one : statuses()) {
        if (!one.installed.empty()) {
            here.emplace_back(one.runner->id);
            if (one.latest.empty() || now_seconds() - one.checked_at > kGoodFor) {
                ask.emplace_back(one.runner->id);
            }
        }
    }
    if (!ask.empty()) {
        check(ask, stop);
    }
    for (const std::string& id : here) {
        std::string ignored;
        const Runner* runner = find(id);
        if (runner == nullptr || said_stop(stop)) {
            continue;
        }
        if (const Status now = status(*runner); now.update && !now.removing) {
            start_install(id, ignored);
        }
    }
}

std::unique_ptr<util::FileLock> hold(const Installed& version) {
#if defined(_WIN32)
    const int pid = ::_getpid();
#else
    const int pid = ::getpid();
#endif
    // Ones left by a Crucible that is gone, first.
    std::error_code ec;
    for (fs::directory_iterator it(version.folder, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().filename().string().rfind(kRunning, 0) == 0) {
            bool free = false;
            {
                const util::FileLock mine(it->path());
                free = static_cast<bool>(mine);
            }
            std::error_code each;
            if (free) {
                fs::remove(it->path(), each);
            }
        }
    }
    return std::make_unique<util::FileLock>(version.folder / (kRunning + std::to_string(pid)));
}

void worked(std::string_view id, const Installed& version) {
    const Runner* runner = find(id);
    if (runner == nullptr) {
        return;
    }
    if (!version.proven) {
        std::ofstream(version.folder / kWorked, std::ios::binary) << now_seconds() << '\n';
    }
    for (const Installed& one : versions(id)) {
        if (one.version != version.version && detail::newer(version.version, one.version)) {
            log::note("runtimes: letting go of " + std::string(runner->name) + " " + one.version);
            delete_version(*runner, one);
        }
    }
}

std::optional<Installed> before(std::string_view id, const Installed& version) {
    if (version.proven) {
        return std::nullopt;
    }
    for (Installed& one : versions(id)) {
        if (one.proven && detail::newer(version.version, one.version)) {
            return std::move(one);
        }
    }
    return std::nullopt;
}

void go_back(std::string_view id, const Installed& version, const Installed& to) {
    const Runner* runner = find(id);
    if (runner == nullptr) {
        return;
    }
    std::ofstream(folder_of(id) / "active", std::ios::binary | std::ios::trunc) << to.version << '\n';
    write_json(folder_of(id) / "refused.json", {{"version", version.version}});
    log::note("runtimes: " + std::string(runner->name) + " " + version.version + " starts nothing, back on "
              + to.version);
    delete_version(*runner, version);
}

namespace detail {

bool newer(std::string_view a, std::string_view b) {
    // Number by number; what is between them is not looked at but for a word
    // after the last one, "1.2.0rc1", which is before "1.2.0".
    const auto split = [](std::string_view text) {
        std::vector<long long> numbers;
        bool                   early = false;
        for (std::size_t i = 0; i < text.size();) {
            if (std::isdigit(static_cast<unsigned char>(text[i])) != 0) {
                long long value = 0;
                for (; i < text.size() && std::isdigit(static_cast<unsigned char>(text[i])) != 0; ++i) {
                    value = std::min(value * 10 + (text[i] - '0'), 1'000'000'000'000LL);
                }
                numbers.push_back(value);
            } else {
                const std::string_view rest = text.substr(i);
                early = early || rest.rfind("rc", 0) == 0 || rest.rfind("dev", 0) == 0 || rest.rfind("alpha", 0) == 0
                     || rest.rfind("beta", 0) == 0;
                ++i;
            }
        }
        return std::pair(std::move(numbers), early);
    };
    const auto [left, left_early]   = split(a);
    const auto [right, right_early] = split(b);
    for (std::size_t i = 0; i < std::max(left.size(), right.size()); ++i) {
        const long long x = i < left.size() ? left[i] : left_early ? -1 : 0;
        const long long y = i < right.size() ? right[i] : right_early ? -1 : 0;
        if (x != y) {
            return (i >= left.size() || i >= right.size()) && (left_early != right_early) ? right_early : x > y;
        }
    }
    return !left_early && right_early;
}

std::string version_of_tag(std::string_view tag) {
    const bool v = tag.size() > 1 && (tag[0] == 'v' || tag[0] == 'V')
                && std::isdigit(static_cast<unsigned char>(tag[1])) != 0;
    return std::string(v ? tag.substr(1) : tag);
}

Latest read_release(const Runner& runner, std::string_view release_json, const Machine& machine) {
    Latest     out;
    const json said = json::parse(release_json, nullptr, /*allow_exceptions=*/false);
    if (!said.is_object()) {
        return out;
    }
    out.version = version_of_tag(said.value("tag_name", std::string()));
    std::vector<std::string>     names;
    std::map<std::string, Asset> all;
    if (const auto assets = said.find("assets"); assets != said.end() && assets->is_array()) {
        for (const json& asset : *assets) {
            Asset one;
            one.name  = asset.value("name", std::string());
            one.url   = asset.value("browser_download_url", std::string());
            one.bytes = asset.value("size", std::uint64_t{0});
            if (const auto digest = asset.find("digest"); digest != asset.end() && digest->is_string()) {
                one.digest = digest->get<std::string>();
            }
            names.push_back(one.name);
            all[one.name] = std::move(one);
        }
    }
    for (const std::string& name : runner.pick(machine, names)) {
        out.files.push_back(all[name]);
    }
    if (out.files.empty()) {
        out.problem = "No build for this machine";
    }
    return out;
}

std::string pinned_version(std::string_view pyproject, std::string_view package) {
    const auto digits_from = [&](std::size_t at) {
        std::size_t end = at;
        while (end < pyproject.size()
               && (std::isalnum(static_cast<unsigned char>(pyproject[end])) != 0 || pyproject[end] == '.')) {
            ++end;
        }
        return std::string(pyproject.substr(at, end - at));
    };
    for (const std::string& mark : {std::string(package) + "-", std::string(package) + "=="}) {
        for (std::size_t at = pyproject.find(mark); at != std::string_view::npos; at = pyproject.find(mark, at + 1)) {
            const std::size_t from = at + mark.size();
            if (from < pyproject.size() && std::isdigit(static_cast<unsigned char>(pyproject[from])) != 0) {
                return digits_from(from);
            }
        }
    }
    return {};
}

bool UvProgress::read(std::string_view line) {
    while (!line.empty() && std::isspace(static_cast<unsigned char>(line.back())) != 0) {
        line.remove_suffix(1);
    }
    const auto after = [&line](std::string_view word) {
        const std::size_t at = line.find(word);
        return at == std::string_view::npos || at > 1 ? std::string_view() : line.substr(at + word.size());
    };
    if (const std::string_view rest = after("Downloading "); !rest.empty()) {
        const std::size_t open = rest.rfind(" (");
        if (open == std::string_view::npos) {
            return false;
        }
        const std::string size(rest.substr(open + 2));
        char*             unit  = nullptr;
        double            bytes = std::strtod(size.c_str(), &unit);
        bytes *= unit != nullptr && *unit == 'G' ? 1 << 30 : unit != nullptr && *unit == 'M' ? 1 << 20 : 1 << 10;
        started.emplace_back(std::string(rest.substr(0, open)), bytes);
        return true;
    }
    if (const std::string_view rest = after("Downloaded "); !rest.empty()) {
        for (auto& [name, bytes] : started) {
            if (name == rest) {
                done += bytes;
                bytes = -bytes;   // counted: a second one of the name is another
                name.clear();
                return true;
            }
        }
    }
    return false;
}

double UvProgress::part() const {
    double total = 0;
    for (const auto& [name, bytes] : started) {
        total += bytes < 0 ? -bytes : bytes;
    }
    return total > 0 ? done / total : -1;
}

bool ask_latest(const Runner& runner, const Machine& machine, Latest& out, std::string& error, const Stop& stop) {
    const Places at = places();
    std::string  body;
    if (runner.source == Source::Release) {
        const std::string releases = at.api + "/repos/" + std::string(runner.repository) + "/releases/";
        if (!read_url(releases + "latest", body, error, stop)) {
            return false;
        }
        if (!runner.points_to.empty()) {
            const json  said = json::parse(body, nullptr, /*allow_exceptions=*/false);
            std::string where;
            if (const auto assets = said.is_object() ? said.find("assets") : said.end();
                said.is_object() && assets != said.end() && assets->is_array()) {
                for (const json& asset : *assets) {
                    if (asset.value("name", std::string()) == runner.points_to) {
                        where = asset.value("browser_download_url", std::string());
                    }
                }
            }
            // One that has the files on it itself needs no pointer.
            if (!where.empty()) {
                std::string tag;
                if (!read_url(where, tag, error, stop)) {
                    return false;
                }
                while (!tag.empty() && std::isspace(static_cast<unsigned char>(tag.back())) != 0) {
                    tag.pop_back();
                }
                if (tag.empty() || tag.find_first_of("/\\ \n\"") != std::string::npos) {
                    error = std::string(runner.name) + " names no release";
                    return false;
                }
                if (!read_url(releases + "tags/" + tag, body, error, stop)) {
                    return false;
                }
            }
        }
        out = read_release(runner, body, machine);
    } else if (runner.source == Source::Packages) {
        const Packages packages = runner.packages(machine);
        if (packages.app.empty()) {
            if (!read_url(at.pypi + "/" + packages.main + "/json", body, error, stop)) {
                return false;
            }
            const json said = json::parse(body, nullptr, /*allow_exceptions=*/false);
            if (said.is_object() && said.contains("info") && said["info"].is_object()) {
                out.version = said["info"].value("version", std::string());
            }
        } else {
            if (!read_url(at.raw + "/" + packages.app + "/HEAD/pyproject.toml", body, error, stop)) {
                return false;
            }
            out.version = pinned_version(body, packages.main);
        }
    }
    // It becomes the name of a folder.
    if (out.version.empty() || out.version.front() == '.' || out.version.size() > 80
        || out.version.find_first_of("/\\:*?\"<>| \n\t") != std::string::npos) {
        error = std::string(runner.name) + "'s newest version could not be read";
        return false;
    }
    return true;
}

namespace {

/// Enough room for it, or why not: found out before two gigabytes are fetched
/// and not after.
bool room_for(std::uint64_t bytes, std::string& error) {
    std::error_code ec;
    fs::create_directories(runners_dir(), ec);
    const fs::space_info space = fs::space(runners_dir(), ec);
    if (ec || space.available >= bytes) {
        return true;
    }
    error = "Needs about " + format::bytes(bytes) + " of disk, and " + format::bytes(space.available) + " is free";
    return false;
}

bool install_release(const Runner& runner, const Latest& latest, const fs::path& folder, fs::path& program,
                     std::string& error, const Say& say, const Stop& stop) {
    std::uint64_t total = 0;
    for (const Asset& file : latest.files) {
        total += file.bytes;
        if (ends(file.name, ".zst") && !util::on_path("zstd")) {
            error = std::string(runner.name) + "'s download needs zstd to unpack it. Install zstd and try again";
            return false;
        }
    }
    if (!room_for(total * 7 / 2, error)) {
        return false;
    }
    std::uint64_t in = 0;
    for (const Asset& file : latest.files) {
        const fs::path to = folder / file.name;
        say("Downloading", total > 0 ? static_cast<double>(in) / static_cast<double>(total) : -1);
        if (!fetch(file.url, to, error, stop, [&](std::uint64_t got) {
                say("Downloading", total > 0 ? static_cast<double>(in + got) / static_cast<double>(total) : -1);
            })) {
            return false;
        }
        constexpr std::string_view kSha = "sha256:";
        if (file.digest.rfind(kSha, 0) == 0) {
            say("Checking", -1);
            const std::string is = util::sha256_file(to, stop);
            if (said_stop(stop)) {
                error = kStopped;
                return false;
            }
            if (is != file.digest.substr(kSha.size())) {
                error = file.name + " is not the file that was published. Try again";
                return false;
            }
        }
        in += file.bytes;
    }
    say("Unpacking", -1);
    std::error_code ec;
    for (const Asset& file : latest.files) {
        const fs::path from = folder / file.name;
        if (is_archive(file.name)) {
            if (!unpack(from, folder, false, error, stop)) {
                return false;
            }
            fs::remove(from, ec);
        } else {
            // The program itself, by the name it goes by here.
            const fs::path own = folder / on_this_system(runner.program);
            fs::rename(from, own, ec);
            make_runnable(own);
        }
    }
    if (runner.settle != nullptr && !runner.settle(folder, stop, error)) {
        return false;
    }
    program = find_program(folder, on_this_system(runner.program));
    if (program.empty()) {
        error = "the download holds no " + std::string(runner.program);
        return false;
    }
    make_runnable(program);
    return true;
}

bool install_packages(const Runner& runner, const Machine& machine, const Latest& latest, const fs::path& folder,
                      fs::path& program, std::string& error, const Say& say, const Stop& stop) {
    const Packages packages = runner.packages(machine);
    // An update fetches what changed, which is seldom most of it.
    if (versions(runner.id).empty() && !room_for(runner.download * 23 / 10, error)) {
        return false;
    }
    std::optional<Installed> tool = installed("uv");
    if (!tool) {
        say("Getting uv", -1);
        Latest newest;
        if (!ask_latest(uv(), machine, newest, error, stop)
            || !install(uv(), machine, newest, error, [&](const std::string&, double part) { say("Getting uv", part); },
                        stop)) {
            return false;
        }
        tool = installed("uv");
        if (!tool) {
            error = "uv could not be installed";
            return false;
        }
    }
    const fs::path environment = folder / "env";
    const auto     run_uv      = [&](std::vector<std::string> argv, UvProgress* progress) {
        argv.insert(argv.begin(), tool->program.string());
        // A day: a slow line, and Stop for the rest.
        const util::Ran ran = util::run(argv, folder, uv_environment(), 24 * 3600, stop, 64 << 10,
                                        [&](std::string_view line) {
                                            if (progress == nullptr) {
                                                return;
                                            }
                                            if (progress->read(line)) {
                                                say("Downloading", progress->part());
                                            } else if (line.rfind("Prepared", 0) == 0) {
                                                say("Installing", -1);
                                            }
                                        });
        if (ran.started && ran.status == 0) {
            return true;
        }
        if (ran.stopped || said_stop(stop)) {
            error = kStopped;
            return false;
        }
        // What went wrong is at the end, under the downloads.
        std::vector<std::string> lines;
        std::string              line;
        for (std::istringstream in(ran.started ? ran.output : ran.error); std::getline(in, line);) {
            if (line.find("Downloading ") > 1 && line.find("Downloaded ") > 1) {
                lines.push_back(line);
            }
        }
        std::string said;
        for (std::size_t i = lines.size() > 8 ? lines.size() - 8 : 0; i < lines.size(); ++i) {
            said += (said.empty() ? "" : "\n") + lines[i];
        }
        error = said.empty() ? "uv stopped" : said.substr(0, 1200);
        return false;
    };
    say("Getting Python", -1);
    if (!run_uv({"venv", "--python", packages.python, environment.string()}, nullptr)) {
        return false;
    }
    std::string what = packages.main;
    if (!packages.app.empty()) {
        const fs::path archive = folder / "app.tar.gz";
        const fs::path app     = folder / "app";
        std::error_code ec;
        fs::create_directories(app, ec);
        if (!fetch(places().code + "/" + packages.app + "/tar.gz/HEAD", archive, error, stop)
            || !unpack(archive, app, true, error, stop)) {
            return false;
        }
        fs::remove(archive, ec);
        what = app.string();
    }
    if (!packages.extra.empty()) {
        what += "[" + packages.extra + "]";
    }
    if (packages.app.empty()) {
        what += "==" + latest.version;
    }
    std::vector<std::string> argv{"pip", "install", "--python", python_of(environment).string()};
    if (packages.torch_for_driver) {
        argv.push_back("--torch-backend=auto");
    }
    argv.push_back(std::move(what));
    argv.insert(argv.end(), packages.with.begin(), packages.with.end());
    say("Looking", -1);
    UvProgress progress;
    if (!run_uv(std::move(argv), &progress)) {
        return false;
    }
    program = python_of(environment);
    return true;
}

}  // namespace

bool install(const Runner& runner, const Machine& machine, const Latest& latest, std::string& error, const Say& say,
             const Stop& stop) {
    const fs::path  folder = folder_of(runner.id) / latest.version;
    std::error_code ec;
    if (read_version(folder)) {
        return true;   // here already, whole
    }
    if (in_use(folder)) {
        error = std::string(runner.name) + " " + latest.version + " is running a model";
        return false;
    }
    fs::remove_all(folder, ec);
    fs::create_directories(folder, ec);
    std::ofstream(folder / kUnfinished, std::ios::binary) << now_seconds() << '\n';
    fs::path   program;
    const bool ok = runner.source == Source::Release
                        ? install_release(runner, latest, folder, program, error, say, stop)
                        : install_packages(runner, machine, latest, folder, program, error, say, stop);
    if (!ok) {
        fs::remove_all(folder, ec);
        return false;
    }
    write_json(folder / kRecord, {{"version", latest.version},
                                  {"program", program.lexically_relative(folder).generic_string()},
                                  {"bytes", size_of(folder)},
                                  {"installed_at", now_seconds()}});
    fs::remove(folder / kUnfinished, ec);
    if (!read_version(folder)) {
        error = std::string(runner.name) + " could not be written to " + folder.string();
        return false;
    }
    return true;
}

void settle() {
    State&                       s = state();
    std::unique_lock<std::mutex> lock(s.mutex);
    s.idle.wait(lock, [&s] { return !s.running && s.checking == 0 && s.line.empty() && s.deleting == 0; });
}

}  // namespace detail

}  // namespace crucible::runner
