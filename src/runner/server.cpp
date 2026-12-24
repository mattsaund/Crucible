// SPDX-License-Identifier: MIT
#include "crucible/runner/server.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <fstream>
#include <system_error>
#include <utility>

#include <nlohmann/json.hpp>

#include "crucible/config/paths.hpp"
#include "crucible/lab/pyenv.hpp"
#include "crucible/llm/mlx_model.hpp"
#include "crucible/util/http.hpp"
#include "crucible/util/log.hpp"
#include "crucible/util/subprocess.hpp"
#include "crucible/util/text.hpp"

#if defined(_WIN32)
#  define WIN32_LEAN_AND_MEAN
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <arpa/inet.h>
#  include <netinet/in.h>
#  include <signal.h>
#  include <sys/socket.h>
#  include <unistd.h>
#endif

namespace crucible::runner {
namespace {

using Clock  = std::chrono::steady_clock;
using json   = nlohmann::json;
namespace fs = std::filesystem;

/// How long a model may take to come up. A large one is tens of gigabytes read
/// from a disk, and a slow disk makes that minutes.
constexpr auto kStartLimit = std::chrono::minutes(20);

/// How long the first answer may take: a runtime that compiles its kernels for
/// the card does it here, once.
constexpr int kFirstAnswerSeconds = 900;

/// The lines kept for saying what went wrong.
constexpr std::size_t kTail = 60;
/// While it starts. vLLM says why it does not start two hundred lines before
/// it ends: each of its processes prints how the news of it came to it.
constexpr std::size_t kStartTail = 1000;

#if defined(_WIN32)
using Socket = SOCKET;
constexpr Socket kNoSocket = INVALID_SOCKET;
void close_socket(Socket s) { ::closesocket(s); }
bool sockets_ready() {
    static const bool ready = [] {
        WSADATA data;
        return ::WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }();
    return ready;
}
#else
using Socket = int;
constexpr Socket kNoSocket = -1;
void close_socket(Socket s) { ::close(s); }
bool sockets_ready() { return true; }
#endif

sockaddr_in loopback(int port) {
    sockaddr_in address{};
    address.sin_family      = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port        = htons(static_cast<std::uint16_t>(port));
    return address;
}

/// Whether anything listens on `port` here. Asked before a request is made,
/// many times over while a model loads: a connection refused costs nothing.
bool listening(int port) {
    if (!sockets_ready()) {
        return true;
    }
    const Socket s = ::socket(AF_INET, SOCK_STREAM, 0);
    if (s == kNoSocket) {
        return true;
    }
    const sockaddr_in address = loopback(port);
    const bool        up = ::connect(s, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0;
    close_socket(s);
    return up;
}

fs::path log_of(const Runner& runner) {
    return runner.source == Source::Trainer ? paths::data_dir() / "mlx-server.log" : folder_of(runner.id) / "server.log";
}

/// What a runtime is started with besides its own: a home of its own, so its
/// caches go with it when it is deleted and no login of the user's is found in
/// theirs, and nothing said to anybody.
std::vector<std::string> surroundings(const Runner& runner, const fs::path& home) {
    std::vector<std::string> env{"PYTHONUNBUFFERED=1", "PYTHONNOUSERSITE=1", "HF_HUB_OFFLINE=1", "TRANSFORMERS_OFFLINE=1",
                                 "DO_NOT_TRACK=1",     "HF_HUB_DISABLE_TELEMETRY=1", "NO_COLOR=1"};
    if (runner.source == Source::Trainer) {
        // A local folder, never a download: a name that looked like a
        // Hugging Face repository would otherwise be fetched.
        env.push_back("HF_HOME=" + (lab::pyenv::root() / "huggingface").string());
        return env;
    }
    env.push_back("HF_HOME=" + (home / "huggingface").string());
#if !defined(_WIN32)
    env.push_back("HOME=" + home.string());
    env.push_back("XDG_CACHE_HOME=" + (home / ".cache").string());
    env.push_back("XDG_CONFIG_HOME=" + (home / ".config").string());
    env.push_back("XDG_DATA_HOME=" + (home / ".local" / "share").string());
#endif
    return env;
}

std::string lowered(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

/// `line` as it would look on a screen: without what colors it, what a
/// progress bar wrote over, and bytes that are no letters.
std::string on_screen(const std::string& line) {
    std::string out;
    for (std::size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (c == '\x1b') {
            // "ESC [ 31 m", and the rare "ESC (B" and "ESC ] title BEL".
            if (i + 1 < line.size() && line[i + 1] == '[') {
                i += 2;
                while (i < line.size() && (line[i] < '@' || line[i] > '~')) {
                    ++i;
                }
            } else if (i + 1 < line.size() && line[i + 1] == ']') {
                i = std::min(line.find('\a', i), line.size());
            } else {
                i += 2;
            }
        } else if (c == '\r') {
            if (line.find_first_not_of("\r\n \t", i) != std::string::npos) {
                out.clear();
            }
        } else if (static_cast<unsigned char>(c) >= 0x20 || c == '\t') {
            out += c;
        }
    }
    return crucible::detail::console_to_utf8(out);
}

/// Whether `done` comes true within half a second.
bool wait_a_moment(const std::function<bool()>& done) {
    const auto until = Clock::now() + std::chrono::milliseconds(500);
    while (!done()) {
        if (Clock::now() > until) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return true;
}

}  // namespace

namespace detail {

int free_port() {
    if (!sockets_ready()) {
        return 0;
    }
    const Socket s = ::socket(AF_INET, SOCK_STREAM, 0);
    if (s == kNoSocket) {
        return 0;
    }
    sockaddr_in address = loopback(0);
#if defined(_WIN32)
    int length = sizeof(address);
#else
    socklen_t length = sizeof(address);
#endif
    int port = 0;
    if (::bind(s, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0
        && ::getsockname(s, reinterpret_cast<sockaddr*>(&address), &length) == 0) {
        port = ntohs(address.sin_port);
    }
    close_socket(s);
    return port;
}

std::string telling_line(const std::deque<std::string>& lines, bool sure) {
    std::string found;
    int         best = 0;
    for (const std::string& printed : lines) {
        const std::string line  = on_screen(printed);
        const std::string low   = lowered(line);
        const auto        holds = [&low](const char* what) { return low.find(what) != std::string::npos; };
        int               rank  = 0;
        if (holds("out of memory") || holds("outofmemory") || holds(" [type=")) {
            rank = 4;   // the last is what a setting was refused for
        } else if (holds("see root cause above") || holds("see stack trace") || holds("process is not alive")
                   || holds("worker crashed") || holds("validation error for ")) {
            rank = 1;   // points at another line, which says more
        } else if (holds("error: ") || holds("exception: ") || holds("error loading") || holds("unsupported")
                   || holds("not supported") || holds("unknown model")) {
            rank = 3;
        } else if (holds("error") || holds("failed") || holds("could not") || holds("cannot")) {
            rank = 2;
        } else if (low.find_first_not_of(" \t\r^~=-") != std::string::npos) {
            rank = 1;
        }
        // A line of source under a traceback says nothing to anybody.
        if (low.rfind("  ", 0) == 0 && rank < 4) {
            rank = rank == 3 ? 1 : 0;
        }
        if (rank > (sure ? 2 : 0) && rank >= best) {
            best  = rank;
            found = line;
        }
    }
    // "(APIServer pid=42)   Value error, why [type=value_error, input_value=...]"
    // is "why".
    if (const std::size_t end = found.find(" [type="); end != std::string::npos) {
        found.resize(end);
        for (const char* mark : {" pid=", "alue error, "}) {
            if (const std::size_t at = found.find(mark); at != std::string::npos) {
                const std::size_t from = mark[0] == ' ' ? found.find(')', at) : at + std::string_view(mark).size() - 1;
                found = from == std::string::npos ? found : found.substr(from + 1);
            }
        }
    }
    // "(EngineCore pid=42) ERROR 12-23 04:51:57 [core.py:842] ValueError: why"
    // is "ValueError: why".
    const auto of_a_name = [&found](std::size_t i) {
        const char c = found[i];
        return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '.'
            || (c == ':' && (found[i + 1] == ':' || (i > 0 && found[i - 1] == ':')));   // "vk::"
    };
    for (const char* mark : {"Error: ", "Exception: "}) {
        if (const std::size_t at = found.find(mark); at != std::string::npos) {
            std::size_t start = at;
            while (start > 0 && of_a_name(start - 1)) {
                --start;
            }
            found = found.substr(start);
            // "InductorError: RuntimeError: why": the inner one is what happened.
            for (std::size_t inner = found.find(": ") + 2, end = inner;; inner = found.find(": ") + 2, end = inner) {
                while (end < found.size() && of_a_name(end)) {
                    ++end;
                }
                const std::string name = found.substr(inner, end - inner);
                if (found.compare(end, 2, ": ") != 0
                    || (name.find("Error") == std::string::npos && name.find("Exception") == std::string::npos)) {
                    break;
                }
                found = found.substr(inner);
            }
            break;
        }
    }
    const std::size_t first = found.find_first_not_of(" \t\r");
    found                   = first == std::string::npos ? std::string() : found.substr(first);
    while (!found.empty() && std::isspace(static_cast<unsigned char>(found.back())) != 0) {
        found.pop_back();
    }
    constexpr std::size_t kLongest = 400;
    if (found.size() > kLongest) {
        std::size_t cut = kLongest;
        while (cut > 0 && (static_cast<unsigned char>(found[cut]) & 0xC0) == 0x80) {
            --cut;   // not in the middle of a letter
        }
        found = found.substr(0, cut) + "...";
    }
    return found;
}

}  // namespace detail

std::string unavailable(const Runner& runner) {
    switch (runner.source) {
        case Source::BuiltIn: return {};
        case Source::Trainer: return mlx::unavailable();
        case Source::Release:
        case Source::Packages: break;
    }
    const std::string needs = runner.needs != nullptr ? runner.needs(machine_here()) : std::string();
    if (!installed(runner.id)) {
        return std::string(runner.name) + " is not installed" + (needs.empty() ? "" : ". " + needs);
    }
    // Here, and the card or the compiler it was installed for is not.
    return needs.empty() ? needs : std::string(runner.name) + " does not run here now. " + needs;
}

const Runner* choose(Format format, std::string_view own, std::string_view standing, std::string_view method) {
    // One that was chosen and has been deleted since leaves its models to the
    // next choice, and has them back when it is installed again.
    const Runner* named = nullptr;
    for (const std::string_view id : {own, standing}) {
        if (const Runner* one = id.empty() ? nullptr : find(id); one != nullptr && one->reads_format(format)) {
            if (one->takes(method) && unavailable(*one).empty()) {
                return one;
            }
            named = named == nullptr ? one : named;
        }
    }
    const Runner* could = nullptr;
    const Runner* reads = nullptr;
    for (const Runner& one : catalog()) {
        if (!one.reads_format(format)) {
            continue;
        }
        reads = reads == nullptr ? &one : reads;
        if (!one.takes(method)) {
            continue;
        }
        // Its own format is what MLX is there for, installed yet or not.
        if (unavailable(one).empty() || (one.source == Source::Trainer && format == Format::Mlx)) {
            return &one;
        }
        if (could == nullptr && one.needs(machine_here()).empty()) {
            could = &one;
        }
    }
    // The one that was asked for says why it is not to be, unless another is
    // what the model takes.
    return named != nullptr && named->takes(method) ? named : could != nullptr ? could : named != nullptr ? named : reads;
}

const Runner* choose_for(const std::filesystem::path& model, std::string_view own,
                         const std::map<std::string, std::string>& standing) {
    const Format format = format_of(model);
    const auto   chosen = standing.find(std::string(format_id(format)));
    return choose(format, own, chosen != standing.end() ? std::string_view(chosen->second) : std::string_view(),
                  quant_method(model));
}

std::string refusal(const Runner& runner, std::string_view method) {
    return runner.takes(method) ? std::string() : std::string(runner.name) + " does not run " + quant_name(method) + " models";
}

std::string lacking(Format format, std::string_view method) {
    std::vector<std::string_view> would;
    bool                          any = true;   // whether every one of them would do
    for (const Runner& one : catalog()) {
        if (!one.reads_format(format)) {
            continue;
        }
        const bool takes = one.takes(method);
        if (takes && unavailable(one).empty()) {
            return {};
        }
        if (one.needs(machine_here()).empty()) {
            any = any && takes;
            if (takes) {
                would.push_back(one.name);
            }
        }
    }
    if (would.empty()) {
        return "Nothing here runs " + (method.empty() ? std::string(format_name(format)) : quant_name(method)) + " models";
    }
    if (any && would.size() > 1) {
        return "Needs a runtime";
    }
    std::string said = "Needs ";
    for (std::size_t i = 0; i < would.size(); ++i) {
        said += (i == 0 ? "" : i + 1 == would.size() ? " or " : ", ") + std::string(would[i]);
    }
    return said;
}

Server::Server() = default;

Server::~Server() { stop(); }

void Server::end_rest() const {
#if !defined(_WIN32)
    // A worker of vLLM's outlives it, and would keep the model on the card.
    if (group_ > 0) {
        ::kill(-static_cast<pid_t>(group_), SIGKILL);
    }
#endif
    group_ = 0;
    if (leash_) {
        leash_->write_line("");   // it has ended: there is nothing left to end
    }
}

bool Server::running() const {
    if (!child_) {
        return false;
    }
    int status = 0;
    if (!child_->try_wait(status)) {
        return true;
    }
    if (group_ > 0) {
        end_rest();
    }
    return false;
}

bool Server::serving(const Ask& ask) const {
    return ask.runner == ask_.runner && ask.model == ask_.model
        && (ask.context == ask_.context || (ask.runner != nullptr && ask.runner->source == Source::Trainer))
        && running();
}

fs::path Server::served() const { return running() ? ask_.model : fs::path(); }

const Runner* Server::runner() const { return running() ? ask_.runner : nullptr; }

std::string Server::base_url() const { return "http://127.0.0.1:" + std::to_string(port_) + "/v1"; }

std::string Server::last_words(bool sure) const {
    // They may still be on their way through the pipe.
    wait_a_moment([this] { return drained_.load(); });
    const std::lock_guard<std::mutex> lock(tail_mutex_);
    return detail::telling_line(tail_, sure);
}

std::optional<std::string> Server::ended() const {
    if (!child_ || ask_.runner == nullptr || !wait_a_moment([this] { return !running(); })) {
        return std::nullopt;
    }
    const std::string said = last_words();
    return std::string(ask_.runner->name) + " stopped by itself" + (said.empty() ? std::string() : ": " + said);
}

void Server::stop() {
    if (child_) {
        child_->terminate();
        child_->wait();
        end_rest();
    }
    if (drain_.joinable()) {
        drain_.join();
    }
    child_.reset();
    if (leash_) {
        leash_->close_input();
        leash_->wait();
        leash_.reset();
    }
    hold_.reset();
    ask_  = {};
    port_ = 0;
}

bool Server::start(const Ask& ask, const Installed& version, const std::function<bool()>& cancel,
                   std::string& error, bool tools) {
    stop();
    const Runner&     runner = *ask.runner;
    const std::string what   = ask.model.filename().string();
    port_ = detail::free_port();
    if (port_ == 0) {
        error = "no port could be found for " + std::string(runner.name);
        return false;
    }
    std::error_code ec;
    const fs::path  home = runner.source == Source::Trainer ? paths::data_dir() : folder_of(runner.id) / "home";
    const fs::path  work = folder_of(runner.id) / "work";
    fs::create_directories(home, ec);
    fs::remove_all(work, ec);
    fs::create_directories(work, ec);

    Launch launch;
    launch.folder  = version.folder;
    launch.program = version.program;
    launch.model   = ask.model;
    launch.format  = format_of(ask.model);
    launch.port    = port_;
    launch.context = ask.context;
    launch.cards   = ask.cards;
    launch.work    = work;
    launch.tools   = tools;
    Command command;
    if (!runner.command(launch, command, error)) {
        return false;
    }
    std::vector<std::string> env = surroundings(runner, home);
    env.insert(env.end(), command.env.begin(), command.env.end());

    util::Subprocess::Streams streams;
    streams.without = util::secrets_here();
    streams.without.insert(streams.without.end(), {"PYTHONPATH", "PYTHONHOME", "VIRTUAL_ENV", "CONDA_PREFIX"});
    if (runner.source != Source::Trainer) {
        hold_ = hold(version);
    }
    child_ = std::make_unique<util::Subprocess>();
    if (!child_->start(command.argv, home, env, error, streams)) {
        child_.reset();
        error = std::string(runner.name) + " could not be started: " + error;
        return false;
    }
    ask_   = ask;
    name_  = command.model;
    tools_ = command.tools;
    lines_ = command.lines;
    {
        const std::lock_guard<std::mutex> lock(tail_mutex_);
        tail_.clear();
        up_ = false;
    }
#if !defined(_WIN32)
    // A server outlives a program that is killed or crashes, and keeps its
    // model on the card with nobody left to stop it. This waits for the end
    // of a pipe this program holds, and ends it then. On Windows the job a
    // child is in does the same.
    group_ = child_->id();
    leash_ = std::make_unique<util::Subprocess>();
    util::Subprocess::Streams held;
    held.input = true;
    std::string ignored;
    if (!leash_->start({"/bin/sh", "-c",
                        "read -r _ || { kill -TERM -- \"-$1\"; sleep 3; kill -KILL -- \"-$1\"; } 2>/dev/null",
                        "crucible-leash", std::to_string(group_)},
                       {}, {}, ignored, held)) {
        leash_.reset();
    }
#endif

    // Read what it prints, all of it, for as long as it runs: a pipe nobody
    // reads fills up and stops the server mid-sentence. Kept in a file, and
    // its last lines in memory for saying what went wrong.
    util::Subprocess* child = child_.get();
    drained_.store(false);
    drain_ = std::thread([this, child, file = log_of(runner), started = command.argv] {
        std::ofstream log(file, std::ios::binary | std::ios::trunc);
        for (const std::string& part : started) {
            log << part << ' ';
        }
        log << '\n';
        std::string line;
        while (child->read_line(line)) {
            log << line << '\n';
            log.flush();
            if (line.size() > 2000) {
                line.resize(2000);
            }
            const std::lock_guard<std::mutex> lock(tail_mutex_);
            tail_.push_back(line);
            while (tail_.size() > (up_ ? kTail : kStartTail)) {
                tail_.pop_front();
            }
        }
        drained_.store(true);
    });

    const auto failed = [&](std::string why) {
        stop();
        error = std::move(why);
        return false;
    };
    const auto ended_early = [&] {
        const std::string said = last_words();
        return std::string(runner.name) + " could not start " + what + (said.empty() ? std::string() : ": " + said);
    };
    const std::string root    = "http://127.0.0.1:" + std::to_string(port_);
    const auto        started = Clock::now();
    for (;;) {
        if (cancel && cancel()) {
            return failed("stopped");
        }
        if (!running()) {
            return failed(ended_early());
        }
        const auto passed = Clock::now() - started;
        if (passed > kStartLimit) {
            return failed(std::string(runner.name) + " took more than twenty minutes to start " + what);
        }
        if (listening(port_)) {
            util::http::Request ask_ready;
            ask_ready.url             = root + command.ready;
            ask_ready.timeout_seconds = 5;
            ask_ready.connect_seconds = 1;
            if (util::http::send(ask_ready, cancel).ok()) {
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(passed < std::chrono::seconds(3) ? 50 : 250));
    }
    if (command.once_up && !command.once_up(root, cancel, error)) {
        const std::string why = running() ? error : ended_early();
        return failed(cancel && cancel() ? "stopped" : why);
    }

    // One word asked of it before it is called ready. A runtime that lists its
    // model may still be unable to answer, and one that compiles for the card
    // does it on the first question, a minute at times: this one, while the
    // seat says it is loading, and not the user's.
    util::http::Request first;
    first.method          = "POST";
    first.url             = root + "/v1/chat/completions";
    first.headers         = {{"Content-Type", "application/json"}};
    first.timeout_seconds = kFirstAnswerSeconds;
    first.body            = json{{"model", name_},
                                 {"messages", {{{"role", "user"}, {"content", "Hi"}}}},
                                 {"max_tokens", 1},
                                 {"stream", false}}
                     .dump(-1, ' ', false, json::error_handler_t::replace);
    const util::http::Response said = util::http::send(first, [&] { return (cancel && cancel()) || !running(); });
    if (cancel && cancel()) {
        return failed("stopped");
    }
    if (!running()) {
        return failed(ended_early());
    }
    if (!said.ok()) {
        // "HTTP 500" says nothing. What it printed over it does.
        const std::string why = said.status >= 500 ? last_words(/*sure=*/true) : std::string();
        return failed(std::string(runner.name) + " loaded " + what + " and would not answer: "
                      + (why.empty() ? said.reason() : why));
    }
    {
        const std::lock_guard<std::mutex> lock(tail_mutex_);
        up_ = true;
    }
    log::note("runtimes: " + what + " is up on " + std::string(runner.name) + " " + version.version + " after "
              + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count())
              + " ms");
    return true;
}

bool Server::serve(const Ask& ask, const std::function<bool()>& cancel, std::string& error) {
    if (serving(ask)) {
        return true;
    }
    if (ask.runner == nullptr || ask.runner->command == nullptr) {
        error = "nothing here serves " + ask.model.filename().string();
        return false;
    }
    if (const std::string why = unavailable(*ask.runner); !why.empty()) {
        stop();
        error = why;
        return false;
    }
    if (ask.runner->source == Source::Trainer) {
        Installed trainer;
        trainer.folder  = lab::pyenv::root();
        trainer.program = lab::pyenv::python();
        return start(ask, trainer, cancel, error);
    }
    const std::optional<Installed> here = installed(ask.runner->id);
    if (!here) {
        error = std::string(ask.runner->name) + " is not installed";
        return false;
    }
    // The reader for a model's calls has a name, which one version may not
    // know. Without one the model is asked in words.
    const auto come_up = [&](const Installed& version) {
        return start(ask, version, cancel, error)
            || (detail::knows_no_reader(error) && start(ask, version, cancel, error, /*tools=*/false));
    };
    if (come_up(*here)) {
        worked(ask.runner->id, *here);
        return true;
    }
    if (error == "stopped") {
        return false;
    }
    // Is it the model, or the version? The one before it says, when this one
    // is new and has yet to start anything.
    if (const std::optional<Installed> older = before(ask.runner->id, *here)) {
        const std::string first = error;
        if (come_up(*older)) {
            go_back(ask.runner->id, *here, *older);
            return true;
        }
        error = error == "stopped" ? error : first;
    }
    return false;
}

}  // namespace crucible::runner
