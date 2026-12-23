// SPDX-License-Identifier: MIT
#include "crucible/runner/ollama.hpp"

#include <cstdint>
#include <fstream>
#include <system_error>

#include <nlohmann/json.hpp>

#include "crucible/util/http.hpp"
#include "crucible/util/platform.hpp"
#include "crucible/util/sha256.hpp"

namespace crucible::runner::ollama {
namespace {

using json   = nlohmann::json;
namespace fs = std::filesystem;

/// How a file is now: the hash noted for it holds while this is the same.
json as_it_is(const fs::path& file) {
    std::error_code ec;
    const auto      size    = fs::file_size(file, ec);
    const auto      written = fs::last_write_time(file, ec);
    return ec ? json() : json{{"size", size}, {"written", written.time_since_epoch().count()}};
}

/// Whether `blob` is a model linked in, and not one of the small files Ollama
/// writes beside it: its settings, its chat template.
bool linked_in(const fs::path& blob) {
    std::error_code ec;
    if (fs::is_symlink(blob, ec)) {
        return true;
    }
    return fs::is_regular_file(blob, ec) && fs::hard_link_count(blob, ec) > 1;
}

}  // namespace

namespace detail {

std::string digest_of(const fs::path& model, const fs::path& store, const std::function<bool()>& cancel) {
    const fs::path    notes = store / "crucible-digests.json";
    const std::string key   = model.string();
    const json        now   = as_it_is(model);
    if (now.is_null()) {
        return {};
    }
    json known;
    if (std::ifstream in(notes, std::ios::binary); in) {
        known = json::parse(in, nullptr, /*allow_exceptions=*/false);
    }
    if (known.is_object()) {
        if (const auto found = known.find(key); found != known.end() && found->is_object()
                                                && found->value("as", json()) == now) {
            if (const std::string digest = found->value("digest", std::string()); digest.size() == 64) {
                return digest;
            }
        }
    } else {
        known = json::object();
    }
    const std::string digest = util::sha256_file(model, cancel);
    if (digest.size() != 64) {
        return {};
    }
    known[key] = json{{"as", now}, {"digest", digest}};
    std::string ignored;   // without the note it is only read again next time
    util::write_file_atomically(notes, known.dump(2), ignored);
    return digest;
}

bool link_into(const fs::path& store, const fs::path& model, const std::string& digest, std::string& error) {
    const fs::path  blobs = store / "blobs";
    const fs::path  blob  = blobs / ("sha256-" + digest);
    std::error_code ec;
    fs::create_directories(blobs, ec);
    // One model at a time, and none kept that is not wanted: a second name
    // for a file would hold its gigabytes after it is deleted.
    std::error_code listed;
    for (fs::directory_iterator it(blobs, listed), end; !listed && it != end; it.increment(listed)) {
        if (it->path() != blob && linked_in(it->path())) {
            fs::remove(it->path(), ec);
        }
    }
    if (fs::exists(blob, ec) && fs::equivalent(blob, model, ec)) {
        return true;
    }
    fs::remove(blob, ec);
    ec.clear();
    fs::create_symlink(model, blob, ec);
    if (ec) {
        // Windows gives links to administrators only, and a second name for a
        // file on the same disk to everybody.
        ec.clear();
        fs::create_hard_link(model, blob, ec);
    }
    if (ec) {
        error = "Ollama's store is on another drive than " + model.filename().string()
              + ", and a link to it could not be made: " + ec.message();
        return false;
    }
    return true;
}

}  // namespace detail

bool tell_of(const std::string& base, const fs::path& store, const fs::path& model, const std::string& name,
             const std::function<bool()>& cancel, std::string& error) {
    const std::string digest = detail::digest_of(model, store, cancel);
    if (digest.empty()) {
        error = cancel && cancel() ? "stopped" : model.filename().string() + " could not be read";
        return false;
    }
    if (!detail::link_into(store, model, digest, error)) {
        return false;
    }
    util::http::Request ask;
    ask.method          = "POST";
    ask.url             = base + "/api/create";
    ask.headers         = {{"Content-Type", "application/json"}};
    ask.timeout_seconds = 600;
    ask.body = json{{"model", name}, {"files", {{model.filename().string(), "sha256:" + digest}}}, {"stream", false}}
                   .dump(-1, ' ', false, json::error_handler_t::replace);
    // It gives every file it is told of the date of now, and that is somebody's
    // model: its own is put back. It is also what says that the file has not
    // changed, or all of it would be read again for its hash each time.
    std::error_code            unread;
    const fs::file_time_type   dated = fs::last_write_time(model, unread);
    const util::http::Response said  = util::http::send(ask, cancel);
    std::error_code            ec;
    if (!unread && fs::last_write_time(model, ec) != dated && !ec) {
        fs::last_write_time(model, dated, ec);
    }
    if (said.ok()) {
        return true;
    }
    if (cancel && cancel()) {
        error = "stopped";
        return false;
    }
    const json  told = json::parse(said.body, nullptr, /*allow_exceptions=*/false);
    std::string why  = told.is_object() && told.contains("error") && told["error"].is_string() ? told["error"].get<std::string>()
                                                                                              : said.reason();
    if (why.find("chtimes") != std::string::npos) {
        why = "it has to set the file's date, and is not allowed to";   // another person's file, or a disk that is only read
    }
    error = "Ollama would not take " + model.filename().string() + ": " + why;
    return false;
}

}  // namespace crucible::runner::ollama
