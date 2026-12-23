// SPDX-License-Identifier: MIT
//
// Scanning, loading and removing the runtimes directory.
#include "crucible/runtime/registry.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <system_error>

#include <nlohmann/json.hpp>

#if defined(_WIN32)
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#else
#  include <dlfcn.h>
#endif

#include <ggml-backend.h>
#include <llama.h>

#include "crucible/config/paths.hpp"
#include "crucible/runtime/cuda_libraries.hpp"
#include "crucible/runtime/prebuilt.hpp"
#include "crucible/util/format.hpp"
#include "crucible/util/subprocess.hpp"

namespace crucible {
namespace {

using json = nlohmann::json;

/// ggml names its modules libggml-<backend>[-<variant>].so, so the backend a
/// file belongs to is the first component after the prefix. The CPU backend
/// ships as a dozen variants (haswell, icelake, ...) that all belong to the
/// same runtime, which is why this maps a file to a *backend* rather than
/// expecting one file per backend.
///
/// The prefix and extension are ggml's, not ours -- see module_prefix().
std::optional<BackendKind> kind_of_module(const std::filesystem::path& file) {
    const std::string name = file.filename().string();

    const std::string_view prefix = module_prefix();
    const std::string_view suffix = module_suffix();
    if (name.rfind(prefix, 0) != 0) {
        return std::nullopt;
    }
    // Only a file ending in exactly the module extension counts. Anything
    // else in the directory -- a half-copied ".new", a leftover versioned
    // alias from an older Crucible -- is the same module under another name,
    // and counting it would double every size shown in settings.
    if (name.size() <= prefix.size() + suffix.size() ||
        name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0) {
        return std::nullopt;
    }

    std::string rest = name.substr(prefix.size());
    rest.erase(rest.size() - suffix.size());

    const std::size_t dash = rest.find('-');
    if (dash != std::string::npos) {
        rest.erase(dash);
    }
    return backend_from_id(rest);
}

/// Every module file in `dir`, grouped by backend.
std::map<BackendKind, std::vector<std::filesystem::path>> modules_in(
    const std::filesystem::path& dir) {
    std::map<BackendKind, std::vector<std::filesystem::path>> found;
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) {
        return found;
    }
    for (const std::filesystem::directory_entry& entry :
         std::filesystem::directory_iterator(dir, ec)) {
        if (entry.is_directory()) {
            continue;
        }
        // A module moved aside while it was loaded (place_module): gone once
        // nothing has it open, which is any start after the one that moved it.
        if (entry.path().extension() == ".old") {
            std::error_code ignored;
            std::filesystem::remove(entry.path(), ignored);
            continue;
        }
        if (const std::optional<BackendKind> kind = kind_of_module(entry.path())) {
            found[*kind].push_back(entry.path());
        }
    }
    for (auto& [kind, files] : found) {
        std::sort(files.begin(), files.end());
    }
    return found;
}

/// ggml's registry of backends and devices: plain lists, which loading a
/// backend appends to and nothing of ggml's guards. Loads happen on the
/// engine's thread at startup and on the runtime builder's after an install,
/// while Setup, the API's workers and the window read the lists, so a load
/// holds this alone and a read shares it.
///
/// Held alone for the call into ggml and for nothing around it: never while
/// modules are scored or NVIDIA's libraries preloaded. A load runs
/// llama.cpp's log callback with it held, so nothing that callback does may
/// read the devices.
///
/// llama.cpp reads the lists too, all through a model load, and shares this
/// for the whole of it. Shared only through RuntimeRegistry::Reading, which
/// knows when its thread already holds it.
///
/// Why that cannot deadlock, for whoever adds a lock around it. The engine
/// takes this inside its host lock: shared for a load, and alone only as the
/// host starts; nothing takes the host lock with this held. Inside a load
/// the only calls out are the progress and stop callbacks and llama.cpp's
/// log, and held alone only the log: they set the window's state, wake it,
/// read flags and write a line, under locks nothing holds while it waits.
/// And a runtime arrives on the builder's thread with nothing held, and asks
/// for the reload once it is registered, on the engine's queue rather than
/// by waiting. So a thread holding this, either way, never waits for one
/// that is waiting for it.
std::shared_mutex g_ggml_registry;

/// How many Readings this thread has open. The first takes the lock and the
/// last lets it go; any between, and devices() asked inside a load, read
/// under the hold the thread already has.
thread_local int t_reading = 0;

/// ggml's device list as it is now, nulls and all, so a position in it is
/// ggml's index. With g_ggml_registry held, shared or alone.
std::vector<ggml_backend_dev_t> listed_devices() {
    std::vector<ggml_backend_dev_t> devices(ggml_backend_dev_count(), nullptr);
    for (std::size_t i = 0; i < devices.size(); ++i) {
        devices[i] = ggml_backend_dev_get(i);
    }
    return devices;
}

/// How many of `devices` each backend Crucible knows registered.
std::map<BackendKind, int> devices_per_backend(const std::vector<ggml_backend_dev_t>& devices) {
    std::map<BackendKind, int> counts;
    for (ggml_backend_dev_t device : devices) {
        if (device == nullptr) {
            continue;
        }
        ggml_backend_reg_t reg = ggml_backend_dev_backend_reg(device);
        if (reg == nullptr) {
            continue;
        }
        if (const std::optional<BackendKind> kind =
                backend_from_reg_name(ggml_backend_reg_name(reg))) {
            ++counts[*kind];
        }
    }
    return counts;
}

/// How many devices ggml registered for each backend it managed to load.
std::map<BackendKind, int> registered_devices() {
    return devices_per_backend(RuntimeRegistry::devices());
}

/// Which of a backend's modules this machine should actually run.
///
/// The CPU backend ships as one module per x86-64 feature level and only one
/// of them may be loaded, so the choice is ggml's own: each module exports
/// `ggml_backend_score`, which returns 0 when the CPU cannot run it and a
/// higher number the more of the machine it uses. ggml's own loader,
/// ggml_backend_load_all_from_path, would ask it; Crucible loads backend by
/// backend (see load_all), so it is asked here, at startup and for a runtime
/// installed later alike.
///
/// dlopen here is a probe, not a load: the winner is closed again and handed
/// to ggml_backend_load, which is the call that registers it.
std::filesystem::path best_module(const std::vector<std::filesystem::path>& files) {
    if (files.size() == 1) {
        return files.front();
    }

    std::filesystem::path best;
    int best_score = 0;
    for (const std::filesystem::path& file : files) {
#if defined(_WIN32)
        HMODULE handle = ::LoadLibraryW(file.wstring().c_str());
        if (handle == nullptr) {
            continue;
        }
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        auto score_fn =
            reinterpret_cast<int (*)()>(::GetProcAddress(handle, "ggml_backend_score"));
        const int score = score_fn != nullptr ? score_fn() : 1;
        ::FreeLibrary(handle);
#else
        void* handle = ::dlopen(file.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (handle == nullptr) {
            continue;
        }
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        auto score_fn = reinterpret_cast<int (*)()>(::dlsym(handle, "ggml_backend_score"));
        const int score = score_fn != nullptr ? score_fn() : 1;
        ::dlclose(handle);
#endif
        if (score > best_score) {
            best_score = score;
            best        = file;
        }
    }
    return best;
}

json read_manifest(const std::filesystem::path& file) {
    std::ifstream in(file);
    if (!in) {
        return json::object();
    }
    json parsed = json::parse(in, nullptr, /*allow_exceptions=*/false);
    return parsed.is_object() ? parsed : json::object();
}

/// Built against another llama.cpp than this binary, by the manifest's word.
/// An unrecorded tag is "cannot tell", not "wrong": a manifest can be lost
/// without the modules being any less valid.
bool stale_in(const json& manifest, BackendKind kind) {
    const auto entry = manifest.find(std::string(backend_info(kind).id));
    if (entry == manifest.end() || !entry->is_object()) {
        return false;
    }
    // A CUDA runtime downloaded before the published one had kernels for
    // Turing: the right llama.cpp, and nothing an RTX 20 can run. On the
    // cards it did have kernels for, it is as good as a new one. See
    // prebuilt::kCudaKernels.
    if (kind == BackendKind::Cuda && entry->value("source", "") == "downloaded") {
        const auto kernels = entry->find("kernels");
        if ((kernels == entry->end() || !kernels->is_number_integer()
             || kernels->get<int>() < prebuilt::kCudaKernels)
            && !prebuilt::old_cuda_kernels_run_here()) {
            return true;
        }
    }
    const std::string tag = entry->value("llama_tag", "");
    return !tag.empty() && tag != RuntimeStatus::required_llama_tag();
}

}  // namespace

namespace {

/// Is there a C++ compiler this build could use?
///
/// Linux only, and deliberately. There PATH is how a compiler is found and its
/// absence is the whole story. It is not the story anywhere else: MSVC lives
/// behind a developer prompt and cmake finds it through the registry, so `cl`
/// missing from PATH is the normal case on a machine that builds perfectly --
/// and a check saying otherwise would disable the button for everyone on
/// Windows. On a Mac /usr/bin/clang++ is a stub that is always present and
/// only works once the command line tools are, which a PATH lookup cannot see.
///
/// So: answer where the answer is knowable, and let cmake report it where it
/// is not.
bool any_compiler() {
#if defined(_WIN32) || defined(__APPLE__)
    return true;
#else
    if (const char* named = std::getenv("CXX"); named != nullptr && *named != '\0') {
        return util::on_path(named);
    }
    for (const char* tool : {"g++", "clang++", "c++"}) {
        if (util::on_path(tool)) {
            return true;
        }
    }
    return false;
#endif
}

}  // namespace

/// The llama.cpp tag this binary was compiled against. CMake passes it in; the
/// fallback keeps a hand-rolled build compiling rather than failing here.
#ifndef CRUCIBLE_LLAMA_TAG
#define CRUCIBLE_LLAMA_TAG "unknown"
#endif

std::string_view RuntimeStatus::required_llama_tag() {
    return CRUCIBLE_LLAMA_TAG;
}

std::string RuntimeStatus::size_label() const {
    return format::bytes(bytes);
}

std::filesystem::path RuntimeRegistry::manifest_file() {
    return paths::backends_dir() / "manifest.json";
}

bool RuntimeRegistry::loadable_backends_supported() {
#ifdef GGML_BACKEND_DL
    return true;
#else
    return false;
#endif
}

std::vector<std::filesystem::path> RuntimeRegistry::modules_of(const std::filesystem::path& dir, BackendKind kind) {
    auto found = modules_in(dir);
    const auto mine = found.find(kind);
    return mine == found.end() ? std::vector<std::filesystem::path>{} : std::move(mine->second);
}

bool RuntimeRegistry::any_installed() {
    return !modules_in(paths::backends_dir()).empty();
}

bool RuntimeRegistry::activate(BackendKind kind, std::string& error) {
    if (!loadable_backends_supported()) {
        error = "this build has its backend compiled in; runtimes cannot be loaded";
        return false;
    }

    // ggml's registry is the source of truth for "already loaded". Asking it
    // rather than remembering ourselves is what makes this safe to call after
    // every build: load_backend() has no duplicate check of its own, and a
    // second registration would give every device an identical twin.
    if (registered_devices().count(kind) != 0) {
        return true;
    }

    const auto installed = modules_in(paths::backends_dir());
    const auto found = installed.find(kind);
    if (found == installed.end() || found->second.empty()) {
        error = std::string(backend_info(kind).name) + " is not installed";
        return false;
    }

    const std::filesystem::path best = best_module(found->second);
    if (best.empty()) {
        error = std::string(backend_info(kind).name) +
                " will not run on this machine (no module scored above zero)";
        return false;
    }

    if (kind == BackendKind::Cuda) {
        cuda_libraries::preload();   // before the module, which needs them
    }

    // Never from inside a load on this thread: the registry to itself waits
    // for every Reading to close, this thread's own among them.
    if (t_reading > 0) {
        error = "could not load " + best.filename().string() + " while this thread loads a model";
        return false;
    }

    // The load is the one change to ggml's registry, so it is made with the
    // registry to itself. And "already loaded" is asked again first, under
    // the same lock: another thread may have loaded this backend while this
    // one was choosing a module, and the devices would then be listed twice.
    bool loaded = false;
    {
        const std::unique_lock<std::shared_mutex> loading(g_ggml_registry);
        if (devices_per_backend(listed_devices()).count(kind) != 0) {
            return true;
        }
        loaded = ggml_backend_load(best.string().c_str()) != nullptr;
    }
    if (!loaded) {
        // NVIDIA's libraries fetched while the old ones were in use go in at
        // the next start, and until then the module has none it can load.
        error = kind == BackendKind::Cuda && cuda_libraries::waiting()
                    ? std::string("restart Crucible to use CUDA: NVIDIA's libraries were in use")
                    : "could not load " + best.filename().string() + " (see the Crucible log)";
        return false;
    }
    return true;
}

namespace {

/// Backends from before each llama.cpp had a folder of its own, loose in
/// runtimes/ with their manifest beside them: moved into backends/<tag>, the
/// folder of the llama.cpp they were built with, once. An update that moves
/// llama.cpp would otherwise find nothing installed and download it all again,
/// CUDA's two hundred megabytes and NVIDIA's libraries with it.
void adopt_loose_backends() {
    const std::filesystem::path runtimes = paths::runtimes_dir();
    const std::filesystem::path loose    = runtimes / "manifest.json";
    std::error_code             ec;
    if (!std::filesystem::is_regular_file(loose, ec)) {
        return;
    }
    std::string tag;
    {
        std::ifstream in(loose);
        const json    manifest = json::parse(in, nullptr, /*allow_exceptions=*/false);
        if (manifest.is_object()) {
            for (const auto& [kind, entry] : manifest.items()) {
                if (entry.is_object() && entry.contains("llama_tag") && entry["llama_tag"].is_string()) {
                    tag = entry["llama_tag"].get<std::string>();
                    break;
                }
            }
        }
    }
    if (tag.empty() || tag.find_first_of("/\\.") != std::string::npos) {
        return;
    }
    const std::filesystem::path into = runtimes / "backends" / tag;
    if (std::filesystem::exists(into / "manifest.json", ec)) {
        return;   // already there: what is loose is left for removal
    }
    std::filesystem::create_directories(into, ec);
    const std::string_view suffix = crucible::module_suffix();
    for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(runtimes, ec)) {
        const std::string name = entry.path().filename().string();
        const bool module = entry.is_regular_file(ec) && name.size() > suffix.size()
                         && name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0;
        if (module || name == "manifest.json") {
            std::error_code moved;
            std::filesystem::rename(entry.path(), into / name, moved);
        }
    }
}

/// Date what this runtime uses today, for llama_versions::tidy to see which
/// folders nothing has used in a while.
void say_used() {
    const auto      now = std::filesystem::file_time_type::clock::now();
    std::error_code ec;   // one that is not there is not in use
    std::filesystem::last_write_time(paths::backends_dir() / "manifest.json", now, ec);
    std::filesystem::last_write_time(
        paths::runtimes_dir() / "core" / CRUCIBLE_VERSION / CRUCIBLE_LLAMA_TAG / "runtime.json", now, ec);
}

}  // namespace

void RuntimeRegistry::load_all() {
    adopt_loose_backends();
    say_used();
    if (!loadable_backends_supported()) {
        return;  // the backend is compiled in; there is nothing to load
    }
    if (t_reading > 0) {
        return;  // inside a load on this thread, which this would wait on: see activate
    }
    // NVIDIA's libraries first, when Crucible fetched them: the CUDA module
    // names them as dependencies and would otherwise not load at all.
    cuda_libraries::preload();
    // Backend by backend, not ggml_backend_load_all_from_path, which opens
    // every module in the folder, a stale one included. See loadable().
    for (const BackendKind kind : loadable()) {
        std::string error;   // ggml logs why a module would not load
        activate(kind, error);
    }
    // The one thing ggml's loader did besides the folder.
    if (const char* extra = std::getenv("GGML_BACKEND_PATH"); extra != nullptr && *extra != '\0') {
        const std::unique_lock<std::shared_mutex> loading(g_ggml_registry);
        ggml_backend_load(extra);
    }
}

std::vector<ggml_backend_dev_t> RuntimeRegistry::devices() {
    const Reading reading;
    return listed_devices();
}

RuntimeRegistry::Reading::Reading() {
    if (t_reading == 0) {
        g_ggml_registry.lock_shared();
    }
    ++t_reading;
}

RuntimeRegistry::Reading::~Reading() {
    if (--t_reading == 0) {
        g_ggml_registry.unlock_shared();
    }
}

void RuntimeRegistry::init_llama() {
    const std::unique_lock<std::shared_mutex> loading(g_ggml_registry);
    llama_backend_init();
}

std::vector<BackendKind> RuntimeRegistry::loadable() {
    const auto installed = modules_in(paths::backends_dir());
    const json manifest  = read_manifest(manifest_file());

    std::vector<BackendKind> result;
    // ggml's order, which is the order the devices are listed in: the GPUs,
    // then the CPU.
    for (const BackendKind kind :
         {BackendKind::Cuda, BackendKind::Metal, BackendKind::Vulkan, BackendKind::Cpu}) {
        if (installed.count(kind) != 0 && !stale_in(manifest, kind)) {
            result.push_back(kind);
        }
    }
    return result;
}

std::vector<RuntimeStatus> RuntimeRegistry::scan() {
    adopt_loose_backends();
    // So that asking a CUDA module for its score -- which loads it -- can
    // find what it depends on. See best_module.
    cuda_libraries::preload();
    const auto installed = modules_in(paths::backends_dir());
    const auto devices   = registered_devices();
    const json manifest  = read_manifest(manifest_file());

    std::vector<RuntimeStatus> result;
    result.reserve(kBackendCount);

    for (const BackendInfo& info : all_backends()) {
        // A backend this machine cannot have is not listed at all. Showing
        // CUDA on a Mac, grayed out with a reason, is a row that can never
        // become anything -- and the list is short enough that every row in it
        // should be one you could act on.
        if (!backend_available_here(info.kind)) {
            continue;
        }
        RuntimeStatus status;
        status.kind = info.kind;

        if (const auto found = installed.find(info.kind); found != installed.end()) {
            status.installed = true;
            status.files     = found->second;
            std::error_code ec;
            for (const std::filesystem::path& file : status.files) {
                status.bytes += std::filesystem::file_size(file, ec);
            }
        }

        if (const auto counted = devices.find(info.kind); counted != devices.end()) {
            status.active       = counted->second > 0;
            status.device_count = counted->second;
        }

        // A CUDA module that is here and not running, with NVIDIA's libraries
        // in neither place it could find them. Said, because otherwise this
        // looks exactly like a machine with no NVIDIA card: installed, no
        // devices, and nothing to explain it. Not while a fetched set waits
        // for the next start to go in: what it needs then is a restart, and
        // installing it again would only download the module again.
        if (info.kind == BackendKind::Cuda && status.installed) {
            status.bytes += cuda_libraries::bytes();
            if (!status.active && !cuda_libraries::usable() && !cuda_libraries::waiting()
                && !cuda_libraries::on_system()) {
                status.missing = "NVIDIA's CUDA runtime and cuBLAS libraries";
            }
        }

        if (const auto entry = manifest.find(std::string(info.id)); entry != manifest.end()) {
            status.llama_tag = entry->value("llama_tag", "");
            status.built_at  = entry->value("built_at", "");
            status.source    = entry->value("source", "");
        }
        status.stale = status.installed && stale_in(manifest, info.kind);

        if (status.files.size() > 1 && !status.stale) {
            // Asked of the modules themselves, the same way activation asks:
            // each exports a score and ggml takes the highest. Reading it here
            // costs a dlopen per module and is what lets the list say which of
            // the fourteen is the one doing the work. Not of a stale runtime,
            // whose modules stay closed: see loadable().
            status.preferred = best_module(status.files);
        }

        // What the build needs, checked before the button is offered rather
        // than discovered five minutes into a log.
        //
        // cmake and a compiler are new here. They were assumed, which was true
        // of an install that compiled Crucible itself and false of every one
        // that did not: somebody who dragged the application out of a .dmg has
        // neither, and the only way they found out was a build that ran for a
        // while and then failed with a line about cmake not being found.
        if (!info.required_tool.empty() && !util::on_path(std::string(info.required_tool))) {
            status.buildable = false;
            status.blocker   = std::string(info.required_tool) + " is not installed";
        } else if (!util::on_path("cmake")) {
            status.buildable = false;
            status.blocker   = "cmake is not installed";
        } else if (!any_compiler()) {
            status.buildable = false;
            status.blocker   = "no C++ compiler found";
        }

        result.push_back(std::move(status));
    }
    return result;
}

bool RuntimeRegistry::remove(BackendKind kind, std::string& error) {
    const BackendInfo& info = backend_info(kind);

    const auto installed = modules_in(paths::backends_dir());
    const auto found = installed.find(kind);
    if (found == installed.end()) {
        error = std::string(info.name) + " is not installed";
        return false;
    }

    // The first thing that went wrong is the one said: a later file that
    // went without trouble does not make it as if it had not happened.
    std::error_code failed;
    for (const std::filesystem::path& file : found->second) {
        // Take any versioned aliases with it. Crucible no longer produces them
        // (see cmake/CrucibleUnversion.cmake), but a runtime built by an older
        // one has libggml-cuda.so.0 and libggml-cuda.so.0.9.4 sitting beside
        // the module, and those would be left behind as several hundred
        // megabytes of orphan.
        std::vector<std::filesystem::path> going;
        std::error_code listing;
        for (const std::filesystem::directory_entry& entry :
             std::filesystem::directory_iterator(file.parent_path(), listing)) {
            const std::string name = entry.path().filename().string();
            if (name.rfind(file.filename().string(), 0) == 0 && entry.path().extension() != ".old") {
                going.push_back(entry.path());
            }
        }
        for (const std::filesystem::path& one : going) {
            std::error_code ec;
            if (!retire_module(one, ec) && !failed) {
                failed = ec;
            }
        }
    }
    if (failed) {
        error = "could not remove " + std::string(info.name) + ": " + failed.message();
        return false;
    }
    std::error_code ec;

    json manifest = read_manifest(manifest_file());
    manifest.erase(std::string(info.id));
    std::ofstream out(manifest_file());
    if (out) {
        out << manifest.dump(2, ' ', false, nlohmann::json::error_handler_t::replace) << '\n';
    }

    // The build tree is far larger than the module and is pure cache.
    std::filesystem::remove_all(paths::runtime_build_dir() / std::string(info.id), ec);
    // And NVIDIA's libraries, which were only ever there for this one.
    if (kind == BackendKind::Cuda) {
        cuda_libraries::remove();
    }
    return true;
}

bool place_module(const std::filesystem::path& from, const std::filesystem::path& to, std::error_code& ec) {
    ec.clear();
    std::filesystem::rename(from, to, ec);
#if defined(_WIN32)
    if (ec && std::filesystem::exists(to)) {
        // Loaded, so not to be replaced: moved aside, which Windows allows of
        // a DLL in use, and the new one put where it was.
        std::filesystem::path aside = to;
        aside += ".old";
        std::error_code moved;
        std::filesystem::remove(aside, moved);
        std::filesystem::rename(to, aside, moved);
        if (!moved) {
            ec.clear();
            std::filesystem::rename(from, to, ec);
        }
    }
#endif
    return !ec;
}

bool retire_module(const std::filesystem::path& file, std::error_code& ec) {
    ec.clear();
    if (std::filesystem::remove(file, ec) || !ec) {
        return true;
    }
#if defined(_WIN32)
    std::filesystem::path aside = file;
    aside += ".old";
    std::error_code moved;
    std::filesystem::remove(aside, moved);
    std::filesystem::rename(file, aside, moved);
    if (!moved) {
        ec.clear();
        return true;
    }
#endif
    return false;
}

}  // namespace crucible
