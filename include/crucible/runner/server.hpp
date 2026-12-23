// SPDX-License-Identifier: MIT
//
// One model, served by a runtime that is not llama.cpp.
//
// The runtime is a program of its own. It is started for the model on a port
// nothing else is using, on this machine and nowhere else, and asked through
// the client a provider is asked through (remote::Hub::local_server). MLX on
// a Mac is one of them, run from Crucible's own Python.
//
// One at a time. Starting one stops the last, when nobody is using it; a GGUF
// expert on llama.cpp stops it too, on the same terms, see engine/leases.hpp.
#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "crucible/runner/catalog.hpp"
#include "crucible/runner/installs.hpp"
#include "crucible/util/file_lock.hpp"

namespace crucible::util {
class Subprocess;
}

namespace crucible::runner {

/// Empty when a model can be run on `runner` here and now; what is in the way
/// otherwise: "vLLM is not installed".
std::string unavailable(const Runner& runner);

/// The runtime a model of `format` runs on: `own`, what its seat says, then
/// `standing`, what is chosen for the format, each when it reads one, and
/// then the usual one. That is llama.cpp for a GGUF, MLX for its own, and
/// otherwise the first that is here, or, with none, the first that could be.
/// Null when nothing reads the format. One that does not take `method`, how
/// the model's weights were rounded off, is passed over for one that does.
const Runner* choose(Format format, std::string_view own, std::string_view standing, std::string_view method = {});

/// The same for the model at `model`, out of `standing`, what is chosen for
/// each format by its id.
const Runner* choose_for(const std::filesystem::path& model, std::string_view own,
                         const std::map<std::string, std::string>& standing);

/// "Transformers does not run AWQ models", or empty when it does.
std::string refusal(const Runner& runner, std::string_view method);

/// Why nothing here runs a model of `format` with its weights rounded off by
/// `method`, or empty when something does: "Needs a runtime", and where not
/// every one of them would do, "Needs vLLM or SGLang".
std::string lacking(Format format, std::string_view method);

class Server {
public:
    /// What to serve, and on what.
    struct Ask {
        const Runner*         runner = nullptr;
        std::filesystem::path model;
        int                   context = 8192;
        std::vector<Card>     cards;   ///< none: the processor
    };

    Server();
    ~Server();
    Server(const Server&)            = delete;
    Server& operator=(const Server&) = delete;

    /// Serve it, and return once it has answered. Whatever was served before
    /// is stopped first. `cancel` is asked while it starts; false with
    /// `error` "stopped" when it said to.
    ///
    /// A version of the runtime that has never started a model and does not
    /// start this one is tried against the one before it: when that one does,
    /// it is the one in use again.
    bool serve(const Ask& ask, const std::function<bool()>& cancel, std::string& error);

    /// Stop serving. Safe to call when nothing is.
    void stop();

    /// True while that is what is served, and its server is up.
    bool serving(const Ask& ask) const;

    /// True while any model is. One that ended by itself is noticed here.
    bool running() const;

    /// The model being served, or empty when none is.
    std::filesystem::path served() const;

    /// What serves it, or null when nothing does.
    const Runner* runner() const;

    /// Where to send requests: "http://127.0.0.1:<port>/v1".
    std::string base_url() const;

    /// What a request calls the model there.
    std::string model_name() const { return name_; }

    /// Whether it reads the calls the model makes: see Command.
    bool reads_calls() const { return tools_; }

    /// Whether an expert is better told the lines all the same: see Command.
    bool wants_lines() const { return lines_; }

    /// What there is to say of one that was up and ended by itself, for when
    /// an answer broke off in the middle. Nothing while it runs, looked at for
    /// a moment: the connection goes just before the program does.
    std::optional<std::string> ended() const;

private:
    bool start(const Ask& ask, const Installed& version, const std::function<bool()>& cancel, std::string& error,
               bool tools = true);

    /// End whatever the server started that is still there once it is gone.
    void end_rest() const;

    /// The line it printed last that says anything, once it has ended.
    std::string last_words(bool sure = false) const;

    std::unique_ptr<util::Subprocess> child_;
    /// Holds the server's life to this program's: see server.cpp.
    std::unique_ptr<util::Subprocess> leash_;
    std::unique_ptr<util::FileLock>   hold_;
    std::thread                       drain_;
    std::atomic<bool>                 drained_{true};   ///< all it printed has been read
    Ask                               ask_;
    std::string                       name_ = "default_model";
    bool                              tools_ = false;
    bool                              lines_ = false;
    int                               port_ = 0;
    mutable std::int64_t              group_ = 0;   ///< its process group, while anything of it may be there

    mutable std::mutex      tail_mutex_;
    std::deque<std::string> tail_;
    bool                    up_ = false;   ///< it has answered: only its last few lines are kept from there on
};

namespace detail {

/// What went wrong, out of the last lines a server printed: the line that
/// says so, rather than the forty of a traceback above it. Any line does for
/// one that ended. With `sure`, only one that names an error, or nothing.
std::string telling_line(const std::deque<std::string>& lines, bool sure = false);

/// A port nothing is listening on, or 0.
int free_port();

}  // namespace detail

}  // namespace crucible::runner
