// SPDX-License-Identifier: MIT
#include "crucible/runtime/prebuilt.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <system_error>

#include <nlohmann/json.hpp>

#include "crucible/runtime/builder.hpp"
#include "crucible/runtime/cuda_libraries.hpp"
#include "crucible/runtime/registry.hpp"
#include "crucible/util/format.hpp"
#include "crucible/util/http.hpp"
#include "crucible/util/subprocess.hpp"

#ifndef CRUCIBLE_LLAMA_TAG
#define CRUCIBLE_LLAMA_TAG "unknown"
#endif
#ifndef CRUCIBLE_VERSION
#define CRUCIBLE_VERSION "0.0.0"
#endif

namespace crucible::prebuilt {
namespace {

using json = nlohmann::json;

constexpr const char* kRepository = "mattsaund/Crucible";

/// Run a command to completion, discarding its output. Its exit status, or -1
/// when it would not start.
int run_quiet(const std::vector<std::string>& argv) {
    util::Subprocess child;
    std::string      error;
    if (!child.start(argv, {}, /*extra_env=*/{}, error)) {
        return -1;
    }
    std::string line;
    while (child.read_line(line)) {
        // Drained rather than ignored: a child whose pipe fills stops.
    }
    return child.wait();
}

}  // namespace

std::string platform_tag() {
#if defined(_WIN32)
    return "windows-x64";   // the only Windows runner, and the only one shipped
#elif defined(__APPLE__)
#  if defined(__aarch64__) || defined(__arm64__)
    return "macos-arm64";
#  else
    return "macos-x64";
#  endif
#elif defined(__linux__)
#  if defined(__x86_64__)
    return "linux-x64";
#  elif defined(__aarch64__)
    return "linux-arm64";
#  else
    return {};
#  endif
#else
    return {};
#endif
}

std::string asset_name(BackendKind kind) {
    return asset_name(kind, CRUCIBLE_LLAMA_TAG);
}

std::string asset_name(BackendKind kind, std::string_view tag) {
    const std::string platform = platform_tag();
    if (platform.empty()) {
        return {};
    }
    // CUDA's says which kernels it has, so one published before them is
    // never taken for one published after: same llama.cpp, same name, else.
    return "runtime-" + std::string(backend_info(kind).id) + "-" + platform + "-" + std::string(tag)
         + (kind == BackendKind::Cuda ? "-k" + std::to_string(kCudaKernels) : std::string()) + ".tar.gz";
}

std::string releases_url() {
    // Another list, for trying a runtime before it is published: a file://
    // address of a list in GitHub's form.
    if (const char* other = std::getenv("CRUCIBLE_RELEASES_URL"); other != nullptr && *other != '\0') {
        return other;
    }
    // The newest thirty: enough to find a newer llama.cpp in, and what goes
    // with it. What this Crucible came with is on its own release, wherever
    // that is in the list by now: see try_install.
    return std::string("https://api.github.com/repos/") + kRepository
         + "/releases?per_page=30";
}

std::string find_asset(std::string_view releases_json, std::string_view name, std::uint64_t* bytes) {
    const json parsed = json::parse(releases_json, nullptr, /*allow_exceptions=*/false);
    if (!parsed.is_array()) {
        return {};   // a rate-limit note, an error, or nothing published yet
    }
    for (const json& release : parsed) {
        const auto assets = release.find("assets");
        if (assets == release.end() || !assets->is_array()) {
            continue;
        }
        for (const json& asset : *assets) {
            const auto asset_name_field = asset.find("name");
            const auto url              = asset.find("browser_download_url");
            if (asset_name_field == asset.end() || !asset_name_field->is_string() ||
                url == asset.end() || !url->is_string()) {
                continue;
            }
            if (asset_name_field->get<std::string>() == name) {
                if (bytes != nullptr) {
                    const auto size = asset.find("size");
                    *bytes = size != asset.end() && size->is_number_unsigned() ? size->get<std::uint64_t>() : 0;
                }
                return url->get<std::string>();
            }
        }
    }
    return {};
}

namespace {

/// What GitHub's API answers at `url`.
bool ask_github(const std::string& url, std::string& body, std::string& error) {
    util::http::Request request;
    request.url             = url;
    request.headers         = {{"Accept", "application/vnd.github+json"}};
    request.timeout_seconds = 15;

    util::http::Response response = util::http::send(request);
    if (!response.ok()) {
        error = "the release list could not be read (" + response.reason() + ")";
        return false;
    }
    body = std::move(response.body);
    return true;
}

}  // namespace

bool fetch_releases(std::string& body, std::string& error) {
    // A list on disk, for trying runtimes before they are published.
    if (const std::string url = releases_url(); url.rfind("file://", 0) == 0) {
        std::ifstream in(std::filesystem::path(url.substr(7)), std::ios::binary);
        if (!in) {
            error = "the release list could not be read from " + url.substr(7);
            return false;
        }
        body.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        return true;
    }
    return ask_github(releases_url(), body, error);
}

bool install(BackendKind kind, const std::string& url, const std::filesystem::path& into,
             std::vector<std::filesystem::path>& written, std::string& error,
             const std::function<void(std::string)>& say, std::uint64_t bytes) {
    if (!util::http::available(error)) {
        return false;
    }
    if (!util::on_path("tar")) {
        error = "tar is needed to unpack a prebuilt runtime";
        return false;
    }

    std::error_code ec;
    std::filesystem::create_directories(into, ec);

    // Unpacked beside the runtimes rather than into them, and moved across only
    // once the whole archive is out. A tar interrupted halfway into the live
    // directory leaves half a backend behind, and half a backend is one ggml
    // will happily load.
    const std::filesystem::path staging = into.parent_path() / "runtime-download";
    const std::filesystem::path archive = into.parent_path() / "runtime-download.tar.gz";
    std::filesystem::remove_all(staging, ec);
    std::filesystem::remove(archive, ec);
    std::filesystem::create_directories(staging, ec);

    const auto clean = [&]() {
        std::error_code cleanup;
        std::filesystem::remove_all(staging, cleanup);
        std::filesystem::remove(archive, cleanup);
    };

    // Half an hour and two retries. A CUDA module is four hundred megabytes
    // before compression and this is the one download here that a slow line
    // can take real time over; ten minutes was a number picked for the small
    // ones, and a timeout mid-download reads to the user as "it does not work"
    // rather than "your connection is slow".
    const std::string size = bytes > 0 ? format::bytes(bytes) : std::string();
    const std::string host = util::http::host_of(url);
    say("downloading " + url.substr(url.rfind('/') + 1) + (size.empty() ? "" : " (" + size + ")")
        + (host.empty() ? "" : " from " + host));
    const auto arrived = [&](std::uint64_t got) {
        say("downloading " + format::bytes(got) + (size.empty() ? "" : " of " + size));
    };
    if (std::string why; !util::http::download(url, archive, 1800, why, {}, arrived)) {
        error = "the download failed: " + why;
        clean();
        return false;
    }

    say("unpacking");
    if (run_quiet({"tar", "-xzf", archive.string(), "-C", staging.string()}) != 0) {
        error = "the archive could not be unpacked";
        clean();
        return false;
    }

    // Everything that looks like a module, wherever the archive put it.
    std::vector<std::filesystem::path> found;
    for (const std::filesystem::directory_entry& entry :
         std::filesystem::recursive_directory_iterator(staging, ec)) {
        if (!entry.is_regular_file()) {
            continue;
        }
        const std::string name = entry.path().filename().string();
        // ggml's own suffix, ".so" on a Mac as well: see backend.hpp.
        const std::string_view suffix = crucible::module_suffix();
        if (name.size() > suffix.size() &&
            name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0) {
            found.push_back(entry.path());
        }
    }
    if (found.empty()) {
        error = "the archive held no modules";
        clean();
        return false;
    }

    // Out with the old set first.
    //
    // The modules are replaced by name, and a name is not stable across a
    // llama.cpp bump: the CPU backend's variants are whatever feature levels
    // that release's compiler knew about. Leave the old ones and the directory
    // accumulates modules from two different llama.cpp builds, with ggml free
    // to score the wrong one highest -- which loads, and then crashes on the
    // first tensor.
    //
    // Best-effort on purpose: on Windows a module that is loaded right now
    // cannot be unlinked, and those are precisely the ones about to be
    // replaced by name anyway.
    //
    // Only from where these go. Each llama.cpp has a folder of backends, and
    // fetching another's (llama_versions::install) once took the running
    // one's from under it.
    for (const std::filesystem::path& old_module : RuntimeRegistry::modules_of(into, kind)) {
        std::error_code ignored;
        std::filesystem::remove(old_module, ignored);
    }

    for (const std::filesystem::path& module : found) {
        const std::filesystem::path landing = into / module.filename();
        if (!place_module(module, landing, ec)) {
            // Across filesystems a rename is not a move. The runtimes directory
            // and the staging directory are siblings, so this is the unusual
            // case rather than the expected one -- but it is not an error.
            std::filesystem::path staged = landing;
            staged += ".new";
            std::filesystem::copy_file(module, staged, std::filesystem::copy_options::overwrite_existing, ec);
            if (!ec) {
                place_module(staged, landing, ec);
            }
        }
        if (ec) {
            error = "could not put " + module.filename().string() + " in place";
            clean();
            return false;
        }
        written.push_back(landing);
    }

    clean();

    // A CUDA module is half of what CUDA needs. The other half is NVIDIA's
    // runtime and cuBLAS, which the toolkit installs and a driver does not --
    // so they come with it, unless this machine already has them. Ones
    // fetched for an older module do not count: see cuda_libraries::complete.
    if (kind == BackendKind::Cuda && !cuda_libraries::complete() && !cuda_libraries::on_system()) {
        if (!cuda_libraries::fetch(error, say)) {
            return false;
        }
    }
    return true;
}

bool old_cuda_kernels_run_here() {
    static const bool runs = [] {
        const std::vector<int> cards = nvidia_capabilities();
        return std::all_of(cards.begin(), cards.end(),
                           [](int card) { return (card >= 86 && card < 90) || (card >= 120 && card < 130); });
    }();
    return runs;
}

bool cuda_cards_supported() {
    const std::vector<int> cards = nvidia_capabilities();
    return std::all_of(cards.begin(), cards.end(), [](int card) { return card >= kCudaFloor; });
}

bool try_install(BackendKind kind, const std::filesystem::path& into,
                 std::vector<std::filesystem::path>& written,
                 const std::function<void(std::string)>& say, std::string& failed) {
    failed.clear();
    const std::string name = asset_name(kind);
    if (name.empty()) {
        return false;   // nothing is published for this platform
    }
    // A card before Turing has no kernels in the published module, so this
    // machine compiles its own, for the cards it has.
    if (kind == BackendKind::Cuda && !cuda_cards_supported()) {
        say("a card older than Turing: compiling for it");
        return false;
    }

    std::string body;
    std::string error;
    if (!fetch_releases(body, error)) {
        return false;
    }
    std::uint64_t bytes = 0;
    std::string   url   = find_asset(body, name, &bytes);
    if (url.empty() && std::getenv("CRUCIBLE_RELEASES_URL") == nullptr) {
        // Thirty releases later, this one's own still has it.
        const std::string own = std::string("https://api.github.com/repos/") + kRepository + "/releases/tags/v"
                              + CRUCIBLE_VERSION;
        if (ask_github(own, body, error)) {
            url = find_asset("[" + body + "]", name, &bytes);
        }
    }
    if (url.empty()) {
        return false;   // this backend is not published, or not for this tag
    }
    if (!install(kind, url, into, written, error, say, bytes)) {
        // The module in place and its libraries not: said, and taken back
        // out, so the runtime is not listed as there and broken.
        if (!written.empty()) {
            failed = error;
            for (const std::filesystem::path& landed : written) {
                std::error_code ec;
                retire_module(landed, ec);
            }
            written.clear();
        }
        return false;
    }
    return true;
}

}  // namespace crucible::prebuilt
