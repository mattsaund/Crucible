// SPDX-License-Identifier: MIT
//
// The delegation loop.
//
// The chat's turns are taken one at a time by the worker thread, which opens
// each in the transcript and hands it to the orchestrator: its rounds are
// decided there and served here (see engine_chat.cpp). The UI hands over a
// prompt and learns how it went through AppState plus a wake callback -- it
// never calls into the engine's internals, and the engine never calls into
// the window toolkit.
//
// The worker is not the only thread that reaches llama.cpp: the orchestrator's
// requests, the API server, a benchmark run and a load for the box's choice
// each run on threads of their own. Every load and free takes host_mutex_, and a model
// somebody is generating with is held by a lease, so none of them frees it
// under its user. See leases.hpp.
//
// Config changes and expert releases ride the same queue as the chat's
// prompts, so they are applied in order and never land in the middle of a
// chat turn.
#include "crucible/engine/engine.hpp"

#include <algorithm>
#include <chrono>
#include <exception>
#include <stdexcept>
#include <system_error>
#include <thread>

#include "crucible/config/gpu_policy.hpp"
#include "crucible/config/paths.hpp"
#include "crucible/lab/python.hpp"
#include "crucible/llm/mlx_model.hpp"
#include "crucible/llm/response_filter.hpp"
#include "crucible/tools/native_tools.hpp"
#include "crucible/tools/workshop.hpp"

#include <fstream>
#include <sstream>
#include "crucible/runtime/registry.hpp"
#include "crucible/session/store.hpp"
#include "crucible/util/format.hpp"
#include "crucible/util/log.hpp"
#include "crucible/util/resources.hpp"

namespace crucible {
namespace {

using Clock = std::chrono::steady_clock;

long ms_since(Clock::time_point start) {
    return static_cast<long>(
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count());
}

}  // namespace

Engine::Engine(Config config, AppState& state, std::function<void()> wake)
    : config_(std::move(config)), state_(state), wake_(std::move(wake)),
      hub_(paths::data_dir() / "spend.json") {
    auto_edits_.store(config_.tools.auto_edits);
    // What the orchestrator asks for, answered on the link's own threads --
    // a chat turn and a benchmark run side by side.
    orchestra_.set_handler([this](const std::string& method, const nlohmann::json& params) {
        return serve(method, params);
    });
}

Engine::~Engine() {
    stop();
}

void Engine::start() {
    if (running_.exchange(true)) {
        return;
    }
    worker_ = std::thread(&Engine::run, this);
    warm_mcp(config());
    // Listening again, if it was when Crucible last closed.
    configure_server(config());
}

void Engine::warm_mcp(const Config& config) {
    const std::lock_guard<std::mutex> lock(mcp_mutex_);
    std::vector<tools::mcp::ServerConfig> servers;
    for (const McpServer& one : config.tools.mcp) {
        tools::mcp::ServerConfig server;
        server.name    = one.name;
        server.command = one.command;
        server.args    = one.args;
        server.enabled = one.enabled;
        for (const auto& [key, value] : one.env) {
            server.env.push_back(key + "=" + value);
        }
        servers.push_back(std::move(server));
    }
    mcp_.configure(servers);
    // One warm-up at a time; the last configuration is the one that counts,
    // and starting a server twice would be two of it. One going already is
    // told to go round again rather than waited for: a server fetched by npx
    // takes its minute, and the engine's queue is not held for it.
    if (!mcp_.any()) {
        return;
    }
    warm_again_ = true;
    if (mcp_warming_) {
        return;
    }
    if (mcp_thread_.joinable()) {
        mcp_thread_.join();   // over: it said so before it ended
    }
    mcp_warming_ = true;
    mcp_thread_  = std::thread([this] {
        for (;;) {
            {
                const std::lock_guard<std::mutex> again(mcp_mutex_);
                if (!warm_again_ || !running_.load(std::memory_order_relaxed)) {
                    mcp_warming_ = false;
                    return;
                }
                warm_again_ = false;
            }
            mcp_.warm();
        }
    });
}

void Engine::stop() {
    if (!running_.exchange(false)) {
        return;
    }
    cancel_.store(true, std::memory_order_relaxed);
    // A request to a provider is blocked reading the next line of the answer,
    // and would keep the worker -- and so the window closing -- waiting on it.
    hub_.interrupt();
    // So does an MCP server still starting, for as long as a minute and a
    // half, and a call to one: the warm-up and the worker can each be in
    // either. They end now, before anything is joined, and no server
    // starts after.
    mcp_.stop_all();
    queued_.notify_all();
    {
        const std::lock_guard<std::mutex> lock(prepare_mutex_);   // so the wait cannot miss it
    }
    prepare_wanted_.notify_all();
    edit_answered_.notify_all();
    leases_.wake_all();

    // The API server before anything is joined: what it is answering stops
    // at the next token, and nothing more comes in while the rest goes.
    // Under the lock a settings save starts it under, so one that saw the
    // engine running has started it before this, and stops with it.
    {
        const std::lock_guard<std::mutex> closing(server_mutex_);
        server_->stop();
    }

    // A benchmark run first: its model is one the worker is about to free.
    // Told to stop, given a moment, and the orchestrator stopped under it if
    // it does not: its pipe closing ends the call the run's thread is
    // blocked in.
    bench_stop_.store(true, std::memory_order_relaxed);
    if (bench_thread_.joinable()) {
        for (int waited = 0; waited < 50 && benching_.load(std::memory_order_relaxed); ++waited) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (benching_.load(std::memory_order_relaxed)) {
            orchestra_.stop();
        }
        bench_thread_.join();
    }
    // And a chat turn, whose loop is the orchestrator's too. Every wait its
    // calls can be in has just been told to stop, so one still being answered
    // a few seconds on is waiting on an orchestrator that has hung -- and
    // stopping that ends the call the worker is blocked in. So it is with
    // the delegator's reading ahead, whose thread the worker joins.
    const auto asking = [this] { return busy_.load(std::memory_order_relaxed) || warming_.load(); };
    for (int waited = 0; waited < 50 && asking(); ++waited) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (asking()) {
        orchestra_.stop();
    }
    if (worker_.joinable()) {
        worker_.join();
    }
    // Nothing is left running behind a window that is gone: not what experts
    // started, and not the MCP servers, which were stopped above.
    processes_.stop_all();
    // Taken out under the lock and joined outside it: the warm-up asks for
    // the lock to see whether to go round again.
    std::thread warming;
    {
        const std::lock_guard<std::mutex> lock(mcp_mutex_);
        warm_again_ = false;
        warming     = std::move(mcp_thread_);
    }
    if (warming.joinable()) {
        warming.join();
    }
}

void Engine::submit(std::string prompt, std::optional<ExpertId> pinned,
                    std::vector<attach::Attachment> attachments) {
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        Request request;
        request.kind        = RequestKind::Prompt;
        request.prompt      = std::move(prompt);
        request.pinned      = std::move(pinned);
        request.attachments = std::move(attachments);
        pending_.push_back(std::move(request));
    }
    queued_.notify_one();
}

attach::Composed Engine::read_attachments(std::vector<attach::Attachment> attachments,
                                          const ChatModel& model,
                                          const std::vector<ChatMessage>& messages,
                                          double share) {
    // A picture sent before keeps the bytes it was sent with; one the window
    // has just sent is remembered for the next time. Under a lock: the
    // orchestrator's calls are answered on threads of the link's own.
    std::unique_lock<std::mutex> remembered(pictures_mutex_);
    for (attach::Attachment& one : attachments) {
        if (one.kind != attach::Kind::Image) {
            continue;
        }
        const auto known = std::find_if(pictures_.begin(), pictures_.end(),
                                        [&](const auto& entry) { return entry.first == one.path; });
        if (one.image.data.empty() && known != pictures_.end()) {
            one.image = known->second;
        } else if (!one.image.data.empty()) {
            if (known != pictures_.end()) {
                pictures_.erase(known);
            }
            pictures_.emplace_back(one.path, one.image);
            if (pictures_.size() > 16) {
                pictures_.erase(pictures_.begin());
            }
        }
    }
    remembered.unlock();

    // What is left of the share once the conversation is in it -- counting
    // no more than a quarter of the share for history, which the overflow
    // policy will trim to make room. A question about a document is about
    // the document more than about what was said three exchanges ago.
    std::vector<ChatMessage> bare;
    for (const ChatMessage& message : messages) {
        if (message.role == "system") {
            bare.push_back(message);
        }
    }
    if (!messages.empty()) {
        bare.push_back(messages.back());
    }
    const int budget  = static_cast<int>(static_cast<double>(model.context_size()) * share);
    const int base    = model.prompt_tokens(bare);
    const int history = std::max(0, model.prompt_tokens(messages) - base);
    const int room    = budget - base - std::min(history, budget / 4);
    // Three characters a token, which errs toward fitting for prose and is
    // about right for code; and never less than a page, so that a model
    // with a small context still sees the start of what it was given.
    const std::size_t chars = std::max<std::size_t>(static_cast<std::size_t>(std::max(room, 0)) * 3, 4000);
    return attach::compose(attachments, chars, model.sees_images());
}

void Engine::write_examples(ExpertId id) {
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        Request request;
        request.kind   = RequestKind::WriteExamples;
        request.expert = std::move(id);
        pending_.push_back(std::move(request));
    }
    queued_.notify_one();
}

std::vector<std::pair<ExpertId, std::vector<std::string>>> Engine::take_written_examples() {
    const std::lock_guard<std::mutex> lock(written_mutex_);
    return std::exchange(written_examples_, {});
}

void Engine::name_session(std::string session, std::filesystem::path root, std::string excerpt,
                          bool spare) {
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        Request request;
        request.kind    = RequestKind::NameSession;
        request.session = std::move(session);
        request.root    = std::move(root);
        request.prompt  = std::move(excerpt);
        request.spare   = spare;
        pending_.push_back(std::move(request));
    }
    queued_.notify_one();
}

std::vector<Engine::SessionName> Engine::take_session_names() {
    const std::lock_guard<std::mutex> lock(written_mutex_);
    return std::exchange(session_names_, {});
}

void Engine::apply_config(Config config) {
    // Now, not when the queue reaches it: see auto_edits_.
    auto_edits_.store(config.tools.auto_edits);
    // And the server's port, address and key, which a turn in progress has
    // nothing to do with. Which model it answers with follows the queue.
    configure_server(config);
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        Request request;
        request.kind   = RequestKind::ApplyConfig;
        request.config = std::move(config);
        pending_.push_back(std::move(request));
    }
    queued_.notify_one();
}

Config Engine::config() const {
    const std::lock_guard<std::mutex> lock(config_mutex_);
    return config_;
}

void Engine::cancel() {
    cancel_.store(true, std::memory_order_relaxed);
    // A turn parked on an edit is inside ask_about_edit, not looking at the
    // flag. Waking it is what lets Stop end a turn that is waiting on you.
    edit_answered_.notify_all();
    // One waiting for a model another seat is holding is in a wait of its
    // own, and looks at the flag when woken.
    leases_.wake_all();
    // And one waiting on a provider is inside a read. A local model looks at
    // the flag between tokens; a remote one may not send a token for a minute
    // while it thinks, and Stop should not take a minute. Only the requests
    // whose switch is this one are cut: the API server's carry on.
    hub_.interrupt();
}

ModelHost::Keep Engine::in_use() const {
    return [this](const std::string& path) { return leases_.held(path); };
}

void Engine::remove_runner(std::string id) {
    runner::mark_removing(id);
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        Request request;
        request.kind   = RequestKind::RemoveRunner;
        request.runner = std::move(id);
        pending_.push_back(std::move(request));
    }
    queued_.notify_one();
}

void Engine::release_all() {
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        Request request;
        request.kind = RequestKind::ReleaseAll;
        pending_.push_back(std::move(request));
    }
    queued_.notify_one();
}

void Engine::release_expert() {
    // Queued rather than done inline, like a config change: it lands between
    // the chat's prompts, in the order it was asked for, never in the middle
    // of a turn.
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        Request request;
        request.kind = RequestKind::ReleaseExpert;
        pending_.push_back(std::move(request));
    }
    queued_.notify_one();
}

void Engine::choose(std::optional<ExpertId> seat, bool load) {
    bool changed = false;
    {
        const std::lock_guard<std::mutex> lock(chosen_mutex_);
        changed = chosen_ != seat;
        chosen_ = seat;
    }
    // A load under way for an earlier choice stops: this one is wanted now.
    if (changed) {
        choices_.fetch_add(1);
    }
    // Said again with every prompt, unchanged and without a load: nothing to
    // do. A change is acted on even without one, so the models the last
    // choice left behind go now rather than when the next prompt needs room.
    if (!load && !changed) {
        return;
    }
    {
        const std::lock_guard<std::mutex> lock(prepare_mutex_);
        if (!running_.load(std::memory_order_relaxed)) {
            return;
        }
        prepare_seat_ = std::move(seat);
        prepare_load_ = load;
        ++prepare_asked_;
        if (!prepare_thread_.joinable()) {
            prepare_thread_ = std::thread(&Engine::prepare_loop, this);
        }
    }
    prepare_wanted_.notify_one();
}

void Engine::prepare_loop() {
    std::uint64_t done = 0;
    for (;;) {
        std::optional<ExpertId> seat;
        std::uint64_t           choice = 0;
        bool                    load   = false;
        {
            std::unique_lock<std::mutex> lock(prepare_mutex_);
            prepare_wanted_.wait(lock, [this, &done] {
                return prepare_asked_ != done || warm_asked_ || !running_.load(std::memory_order_relaxed);
            });
            if (!running_.load(std::memory_order_relaxed)) {
                return;
            }
            if (prepare_asked_ == done) {
                warm_asked_ = false;
                lock.unlock();
                warm_delegator();
                continue;
            }
            seat   = prepare_seat_;
            load   = prepare_load_;
            done   = prepare_asked_;
            choice = choices_.load();
        }
        // A load that throws -- a corrupt GGUF -- is said, not fatal.
        try {
            do_prepare(seat, choice, load);
        } catch (const std::exception& e) {
            state_.set_mood(Mood::Error, e.what());
        } catch (...) {
            state_.set_mood(Mood::Error, "the model did not load");
        }
        if (wake_) {
            wake_();
        }
        want_warm();
    }
}

void Engine::want_warm() {
    if (!unread_.load()) {
        return;
    }
    {
        const std::lock_guard<std::mutex> lock(prepare_mutex_);
        if (!running_.load(std::memory_order_relaxed)) {
            return;
        }
        warm_asked_ = true;
        if (!prepare_thread_.joinable()) {
            try {
                prepare_thread_ = std::thread(&Engine::prepare_loop, this);
            } catch (const std::system_error&) {
                return;   // no thread to be had: the next route reads what it needs
            }
        }
    }
    prepare_wanted_.notify_one();
}

void Engine::warm_delegator() {
    // Whatever would stop it (see cancel_for) keeps it from starting, and asks
    // again once it is over.
    if (is_busy() || warm_off_.load() || serving_.load() > 0 || benching() || seat_chosen()
        || !lab::python::installed()) {
        return;
    }
    {
        const std::lock_guard<std::mutex> host(host_mutex_);
        if (!host_ || !delegator_here()) {
            return;   // read once it is back
        }
    }
    // Before the roster is looked at, so that a change to it, or a load, from
    // here on is read after this.
    unread_.store(false);
    // Said before running_ is asked, and stop() asks the other way round: one
    // of the two sees the other.
    warming_.store(true);
    try {
        nlohmann::json asked = routing_request(config(), {}, std::nullopt);
        asked["context"]     = "warm";
        if (running_.load() && !orchestra_.call("route.warm", asked).value("done", false)) {
            // What stopped it may have been over before this was, and asked
            // then for nothing.
            unread_.store(true);
            want_warm();
        }
    } catch (const std::exception&) {
        // Let go meanwhile, or an orchestrator that went away: the next route
        // reads what it needs, as the first always did, and what is left is
        // gone on with when somebody asks.
        unread_.store(true);
    }
    warming_.store(false);
}

bool Engine::seat_chosen() const {
    const std::lock_guard<std::mutex> lock(chosen_mutex_);
    return chosen_.has_value();
}

CancelCallback Engine::superseded(std::uint64_t choice) const {
    return [this, choice] {
        return choices_.load(std::memory_order_relaxed) != choice || !running_.load(std::memory_order_relaxed);
    };
}

bool Engine::can_answer(const Config& config, const ModelParams& params) {
    if (params.model.empty()) {
        return false;
    }
    if (params.remote()) {
        return config.provider(params.provider) != nullptr;
    }
    std::error_code ec;
    return std::filesystem::exists(params.path, ec);
}

void Engine::rest_seat(const ExpertId& id, const ModelParams& params) {
    std::error_code ec;
    state_.set_seat(id, params.remote() || std::filesystem::exists(params.path, ec) ? SeatPhase::Dormant
                                                                                    : SeatPhase::Missing);
}

void Engine::do_prepare(const std::optional<ExpertId>& seat, std::uint64_t choice, bool load) {
    // Nothing loads for a turn while a benchmark runs, and no turn is
    // answered then either: the choice is kept, and loads with the first
    // prompt after the run.
    if (benching()) {
        return;
    }
    // A newer choice in the box stops whatever this one started, a
    // delegator load among them: the delegator coming back for a choice
    // already taken back would hold the cards the new expert wants.
    const CancelCallback cancel = superseded(choice);
    // The worker makes the host as the engine starts, and the box says which
    // expert it is set to the moment the page opens, which can be before
    // that. Waited for, as the API server and a benchmark wait for it: a
    // choice acted on before then read a host that was not there yet.
    while (!host_ready_.load(std::memory_order_acquire)) {
        if (cancel()) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    // Back to the delegator: the table as any prompt leaves it.
    if (!seat) {
        tidy_models(cancel);
        return;
    }
    const Config      config = this->config();
    const std::string name   = expert_label(config.roster, *seat);
    // Asked for as the prompt's turn will ask for it, with the room for the
    // tools. A prompt opens the Scratchpad when no folder is open, so its
    // turn always has them. Asked for with less, the copy loaded here was
    // too small for the turn, which loaded the file again.
    const ModelParams params = turn_params(config, *seat, true);
    // A seat with nothing that can answer, its file gone from the disk,
    // loads nothing now or for the next prompt, so nothing goes for it.
    // Everything was let go first, and only then did the load find out.
    if (!can_answer(config, params)) {
        if (load && !params.model.empty() && !params.remote()) {
            state_.set_mood(Mood::Error, name + " did not load: model file not found: " + params.path);
        }
        return;
    }
    // An expert chosen: the delegator and every other model nobody is using
    // go now, whether this one is loaded now or by the next prompt, and
    // whether it is a model here or a provider's.
    clear_for(params);
    if (!load || params.remote() || cancel()) {
        return;   // a provider's model is a request away, not a load
    }
    long        load_ms = 0;
    std::string error;
    // Loaded and let go at once: the lease is for a turn, and this is not one.
    const HeldModel held = hold_model(*seat, params, name, cancel, load_ms, error);
    if (held.model == nullptr && !error.empty() && error != "stopped") {
        state_.set_mood(Mood::Error, name + " did not load: " + error);
    } else if (!is_busy()) {
        state_.set_mood(Mood::Idle);
    }
}

void Engine::reload_models() {
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        Request request;
        request.kind = RequestKind::ReloadModels;
        pending_.push_back(std::move(request));
    }
    queued_.notify_one();
}

void Engine::reset_history() {
    const std::lock_guard<std::mutex> lock(mutex_);
    history_.clear();
}

void Engine::approve_edit(bool approved) {
    {
        const std::lock_guard<std::mutex> lock(edit_mutex_);
        // Only while a question is up. A second click on Allow, or one after
        // Stop, was kept, and answered the next edit before it was shown.
        if (!edit_asking_) {
            return;
        }
        edit_approved_ = approved;
    }
    edit_answered_.notify_all();
}

bool Engine::ask_about_edit(const tools::ToolCall& call,
                            const tools::WorkshopSettings& workshop,
                            const CancelCallback& cancel) {
    // What the file is now, so the two can be shown side by side. A path that
    // does not resolve inside the root is not a question to put to the user --
    // run_tool would refuse it anyway, and asking would be asking them to
    // approve something that cannot happen. Nor is a sentence where the path
    // goes: a 1.2B model's WRITE line was its account of the change, and the
    // person was asked about a file named after it.
    const std::optional<std::filesystem::path> target =
        tools::plausible_path(call.argument) ? tools::resolve_in_root(workshop.root, call.argument)
                                             : std::nullopt;
    if (!target) {
        return true;   // let run_tool produce the refusal and its explanation
    }

    auto edit    = std::make_shared<PendingEdit>();
    edit->path   = call.argument;
    edit->after  = call.content;
    // As the write will leave it: the workshop ends every file with a
    // newline, and a preview without one shows a last line being removed
    // that nothing is going to remove.
    if (!edit->after.empty() && edit->after.back() != '\n') {
        edit->after += '\n';
    }
    if (std::ifstream in(*target, std::ios::binary); in) {
        std::ostringstream buffer;
        buffer << in.rdbuf();
        edit->before = buffer.str();
        // A write that leaves the file as it is asks nothing of anybody. A
        // small model checking its work writes the same file again, and the
        // person was asked to approve a change with no change in it.
        if (edit->before == edit->after) {
            return true;
        }
    }

    {
        // Open before it is shown, so the answer to it is the first one kept.
        const std::lock_guard<std::mutex> lock(edit_mutex_);
        edit_approved_.reset();
        edit_asking_ = true;
    }
    state_.set_pending_edit(edit);
    state_.set_mood(Mood::Idle, "waiting on you: " + call.argument);
    if (wake_) {
        wake_();
    }

    bool approved = false;
    {
        std::unique_lock<std::mutex> lock(edit_mutex_);
        edit_answered_.wait(lock, [this, &cancel] {
            // Canceling and shutting down both release the wait. Without them
            // a turn parked on a question nobody is going to answer holds the
            // worker thread for the life of the process -- which is the exact
            // shape of the freeze that the loader used to have.
            return edit_approved_.has_value() || (cancel && cancel())
                || !running_.load(std::memory_order_relaxed);
        });
        approved = edit_approved_.value_or(false);
        edit_approved_.reset();
        edit_asking_ = false;
    }

    state_.set_pending_edit(nullptr);
    if (wake_) {
        wake_();
    }
    return approved;
}

void Engine::stop_runner() {
    runner_.stop();
    runner_stale_ = false;
    if (const std::optional<ExpertId> was = std::exchange(runner_seat_, std::nullopt)) {
        state_.set_seat(*was, SeatPhase::Dormant);
        if (state_.snapshot().resident == was) {
            state_.set_resident(resident_now());
        }
    }
    show_loaded();
}

std::optional<ExpertId> Engine::resident_now() const {
    const std::optional<ExpertId> loaded = host_ ? host_->loaded_expert() : std::nullopt;
    return runner_seat_ && (runner_last_ || !loaded) && runner_.running() ? runner_seat_ : loaded;
}

void Engine::show_loaded() {
    const auto name = [](const std::string& path) { return std::filesystem::path(path).filename().string(); };
    std::vector<LocalModel> models;
    if (host_) {
        if (const LoadedModel* router = host_->router(); router != nullptr) {
            models.push_back({{}, name(router->path()), router->bytes(), true});
        }
    }
    if (const std::filesystem::path delegating = mlx_delegator_.served(); !delegating.empty()) {
        models.push_back({{}, delegating.filename().string(), runner::model_bytes(delegating), true});
    }
    if (host_) {
        for (const ModelHost::Held& held : host_->held()) {
            models.push_back({held.id, name(held.model->path()), held.model->bytes(), false});
        }
    }
    if (runner_seat_ && runner_.running()) {
        // In a process of its own, which holds about what its weights do.
        const std::filesystem::path served = runner_.served();
        models.push_back({*runner_seat_, served.filename().string(), runner::model_bytes(served), false});
    }
    state_.set_local_models(std::move(models));
}

void Engine::restore_history(std::vector<ChatMessage> history) {
    const std::lock_guard<std::mutex> lock(mutex_);
    history_ = std::move(history);
}

void Engine::plan_cards() {
    // Worked out on a copy, with nothing held. Asking every card what it is
    // and what it has free takes most of a second the first time, since each
    // makes its context then, and the window reads the configuration for
    // everything it draws: it stood still until the last card had answered.
    // Only this thread changes config_, so the copy is still what it was when
    // it is put back.
    Config planned = config();
    apply_gpu_policy(planned);
    host_->set_gpu_config(planned.gpu);
    const std::lock_guard<std::mutex> lock(config_mutex_);
    config_ = std::move(planned);
}

void Engine::run() {
    // Constructing the host loads the runtimes, so nothing before this point
    // knows what hardware exists -- which is why the GPU policy is applied
    // here rather than when the config was parsed.
    {
        const std::lock_guard<std::mutex> host(host_mutex_);
        const long began = log::since_start();
        host_ = std::make_unique<ModelHost>(paths::log_file());
        log::note("start: runtimes in " + std::to_string(log::since_start() - began) + " ms, by "
                  + std::to_string(log::since_start()) + " ms");
    }
    host_ready_.store(true, std::memory_order_release);

    // Which cards there are, and how a model would be split across them, is
    // Settings, Hardware's to say. The transcript is for the conversation; a
    // list of devices at the top of every one is not part of it.
    const std::vector<std::string> devices = ModelHost::devices();
    // Said at startup rather than at the first prompt: with no runtime there
    // is no hardware to run a model on, and finding that out only when you
    // have typed a question is the worse way to learn it.
    if (devices.empty()) {
        state_.add_notice(RuntimeRegistry::any_installed()
                              ? "the runtime found no hardware (see Settings, Runtimes)"
                              : "no runtime: install one in Settings, Runtimes");
    }

    // Every load re-plans its own split from live memory, and the host is
    // where that happens. See refresh_gpu_split.
    plan_cards();
    {
        const std::lock_guard<std::mutex> lock(config_mutex_);
        hub_.adopt(config_);
    }

    // Nothing is loaded at startup. The delegator comes when the first prompt
    // needs it, and after each prompt it is brought back for the next one
    // (see settle) -- but a window that was only opened costs no memory on a
    // card somebody may be using for something else.
    state_.configure_seats(config_);
    state_.set_mood(Mood::Idle);
    if (wake_) {
        wake_();
    }

    while (running_.load(std::memory_order_relaxed)) {
        bool idle = false;
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            idle = pending_.empty();
        }
        if (idle) {
            warm_off_.store(false);
            want_warm();
        }
        Request request;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            queued_.wait(lock, [this] {
                return !pending_.empty() || !running_.load(std::memory_order_relaxed);
            });
            if (!running_.load(std::memory_order_relaxed)) {
                break;
            }
            request = std::move(pending_.front());
            pending_.pop_front();
        }
        warm_off_.store(request.kind != RequestKind::Prompt || request.pinned.has_value());

        if (request.kind == RequestKind::ReloadModels) {
            // Order matters: free everything first, then reload. Loading the
            // router while the old expert is still resident would need both in
            // memory at once, which on a machine that was just given a GPU is
            // the moment least likely to have room for it. A model in use --
            // the API server's, mid-answer -- stays until it is let go, and
            // loads the new way the next time it is wanted.
            {
                const std::lock_guard<std::mutex> host(host_mutex_);
                host_->release_experts(in_use());
                state_.set_resident(resident_now());
                show_loaded();
                release_router();
                router_failed_for_.clear();

                // The device list is exactly what just changed, and the split
                // was worked out from the old one.
                plan_cards();
            }

            // Not loaded again here: the next prompt loads it, on the new
            // hardware.
            state_.set_mood(Mood::Idle, "runtime changed");
            if (wake_) {
                wake_();
            }
            continue;
        }

        if (request.kind == RequestKind::ReleaseExpert || request.kind == RequestKind::ReleaseAll) {
            // Eject frees what nobody is using. A model in use goes when it
            // is let go, which the status line says, rather than out from
            // under a sentence it is writing.
            const bool all = request.kind == RequestKind::ReleaseAll;
            bool kept = false;
            {
                const std::lock_guard<std::mutex> host(host_mutex_);
                if (all) {
                    release_router();
                }
                host_->release_experts(in_use());
                if (!leases_.held(runner_.served().string())) {
                    stop_runner();
                }
                kept = host_->expert_count() > 0 || runner_.running();
                state_.set_resident(resident_now());
                show_loaded();
            }
            if (all && !kept) {
                state_.set_linked(std::nullopt);
            }
            state_.set_mood(Mood::Idle, kept ? "released what is not in use"
                                      : all ? "nothing loaded" : "expert released");
            if (wake_) {
                wake_();
            }
            continue;
        }

        if (request.kind == RequestKind::RemoveRunner) {
            {
                const std::lock_guard<std::mutex> host(host_mutex_);
                const runner::Runner* serving = runner_.runner();
                if (serving != nullptr && serving->id == request.runner && !leases_.held(runner_.served().string())) {
                    stop_runner();
                }
            }
            std::string said;   // on its row, for whoever asked
            runner::remove(request.runner, said);
            if (wake_) {
                wake_();
            }
            continue;
        }

        if (request.kind == RequestKind::ApplyConfig) {
            do_apply_config(std::move(request.config));
            // Outside the models' lock, which loads and prompts wait on.
            warm_mcp(config());
            if (wake_) {
                wake_();
            }
            continue;
        }

        if (request.kind == RequestKind::NameSession) {
            try {
                do_name_session(request);
            } catch (...) {
                // A conversation without a name is listed by its first prompt,
                // which is what it was before names existed.
            }
            if (wake_) {
                wake_();
            }
            continue;
        }

        if (request.kind == RequestKind::WriteExamples) {
            // Wrapped for the same reason a prompt is: llama.cpp reports a
            // corrupt GGUF by throwing, and a new expert failing to get its
            // examples must not take the session down with it.
            try {
                do_write_examples(request.expert);
            } catch (const std::exception& e) {
                state_.add_notice(std::string("could not write examples: ") + e.what());
            } catch (...) {
                state_.add_notice("could not write examples");
            }
            if (wake_) {
                wake_();
            }
            continue;
        }

        if (request.prompt.empty()) {
            continue;
        }

        // Sent before a benchmark began and reached only once it had, behind
        // something else in the queue: refused as one sent during it is, and
        // before settle(), which would bring the delegator back beside it.
        if (benching()) {
            std::vector<TurnAttachment> tiles;
            for (const attach::Attachment& one : request.attachments) {
                tiles.push_back(attach::tile_of(one));
            }
            state_.fail_turn(state_.begin_turn(request.prompt, std::move(tiles)), "benchmark running");
            if (wake_) {
                wake_();
            }
            continue;
        }

        busy_.store(true, std::memory_order_relaxed);
        state_.set_busy(true);
        cancel_.store(false, std::memory_order_relaxed);

        // llama.cpp reports some failures (a malformed grammar, a corrupt
        // GGUF) by throwing. Letting that escape the worker would terminate
        // the process, so every request is contained: the turn fails, the
        // session survives.
        try {
            handle(request);
        } catch (const std::exception& e) {
            state_.set_mood(Mood::Error, e.what());
            state_.add_notice(std::string("engine error: ") + e.what());
        } catch (...) {
            state_.set_mood(Mood::Error, "unknown engine error");
            state_.add_notice("engine error: unknown exception");
        }

        busy_.store(false, std::memory_order_relaxed);
        state_.set_busy(false);
        if (wake_) {
            wake_();
        }
        settle();
    }

    // A benchmark still finishing holds its model by a lease, and its
    // questions are read on a thread of its own: it is freed once the run
    // has let go of it. stop() has told it to stop.
    while (benching_.load(std::memory_order_relaxed)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    // A load for the box's choice has been told to stop; it is gone before
    // the models are.
    std::thread preparing;
    {
        const std::lock_guard<std::mutex> lock(prepare_mutex_);
        preparing = std::move(prepare_thread_);
    }
    prepare_wanted_.notify_all();
    if (preparing.joinable()) {
        preparing.join();
    }

    // The API server answers on a thread of its own, with a model from the
    // folder held by a lease rather than by the models' lock. It is stopped,
    // and that thread joined, before the models go. stop() stops it as well,
    // but this thread hears it is to stop first, and it freed the model a
    // request was still reading with: Crucible crashed as it closed. Under
    // the lock configure_server starts it under, so that no settings save
    // can start it again once it is stopped here (see server_mutex_).
    {
        const std::lock_guard<std::mutex> closing(server_mutex_);
        server_->stop();
    }

    // Free the models before the backend goes away, and stop MLX's server and
    // the orchestrator, which are processes of their own and would outlive
    // the window.
    {
        const std::lock_guard<std::mutex> host(host_mutex_);
        host_.reset();
        stop_runner();
        mlx_delegator_.stop();
    }
    orchestra_.stop();
}

void Engine::load_router(const CancelCallback& cancel) {
    // A copy: Settings may be applied as this runs, and the delegator's
    // settings are what is read here.
    const ModelParams router = config().router;
    if (router.model.empty()) {
        // The side menu says "(none)" on the delegator's row, and why.
        state_.set_delegator_problem({});
        state_.set_delegator_ready(true);  // keywords need nothing loaded
        return;
    }

    state_.set_mood(Mood::Loading, "loading the delegator");
    // A load that throws is one that failed (see hold_model). This one is
    // asked for between prompts too (see settle), where nothing caught it and
    // it would have ended the program.
    std::string thrown;
    try {
        if (mlx::is_model_dir(router.path)) {
            load_mlx_router(router, cancel);
        } else {
            load_gguf_router(router, cancel);
        }
        return;
    } catch (const std::exception& e) {
        thrown = e.what();
    } catch (...) {
        thrown = "it could not be read";
    }
    router_failed_for_ = router.path;
    state_.set_delegator_problem(thrown);
    state_.set_delegator_ready(true);
    show_loaded();
}

void Engine::load_gguf_router(const ModelParams& router, const CancelCallback& cancel) {
    // One delegator at a time, so an MLX one set before goes for this.
    mlx_delegator_.stop();
    state_.set_delegator_progress(0.0F);
    if (wake_) {
        wake_();
    }

    std::string error;
    bool        crowded = false;
    // One on another runtime that somebody is using stays where it is, in its
    // own process: the delegator has to fit beside it, as a GGUF expert does
    // (see load_gguf). One nobody is using is stopped when the delegator
    // needs its room, as an expert nobody is using is let go for it (see
    // acquire_router). A lease is taken only under the models' lock, which
    // is held here, so nobody takes it up meanwhile.
    const bool served        = runner_.running();
    const bool beside_served = served && leases_.held(runner_.served().string());
    std::function<void()> idle_served;
    if (served && !beside_served) {
        idle_served = [this] { stop_runner(); };
    }
    LoadedModel* model = host_->acquire_router(
        router,
        [this](float progress) {
            // A number of its own rather than a percentage written into the
            // status line: the panel draws it beside the delegator's name,
            // the same way it draws an expert's.
            state_.set_delegator_progress(progress);
            if (wake_) {
                wake_();
            }
        },
        // Closing the window ends a load as surely as Stop does.
        [this, &cancel] {
            return (cancel ? cancel() : cancel_.load(std::memory_order_relaxed))
                || !running_.load(std::memory_order_relaxed);
        },
        error, in_use(), &crowded, beside_served, idle_served);

    if (model == nullptr && crowded) {
        // Not a broken delegator: the experts in use, on whatever runtime,
        // leave it no room for now. Prompts go on keywords
        // until they are let go, and it is tried again then, so nothing is
        // remembered as a failure.
        state_.set_delegator_problem({});
        state_.set_delegator_ready(true);
        return;
    }
    if (model == nullptr) {
        // A load the user stopped is not a broken delegator, and should be
        // tried again the next time one is wanted. Until it loads, prompts
        // are routed on keywords -- the orchestrator is told it is not there.
        router_failed_for_ = error == "stopped" ? std::string() : router.path;
        // On the delegator's row in the side menu, not in the chat.
        state_.set_delegator_problem(error == "stopped" ? std::string() : error);
        state_.set_delegator_ready(true);
        return;
    }
    router_failed_for_.clear();
    state_.set_delegator_problem({});
    state_.set_delegator_ready(true);
    // What it had read before it was let go is handed on by the host, unless
    // it comes back another way.
    if (!model->has_read()) {
        ++delegator_life_;
    }
    unread_.store(true);
    show_loaded();
}

void Engine::load_mlx_router(const ModelParams& router, const CancelCallback& cancel) {
    // One delegator at a time, so a GGUF one set before goes for this.
    host_->release_router();
    // A spinner rather than a figure, since MLX does not say how far along a
    // load is, as for an MLX expert.
    state_.set_delegator_loading();
    if (wake_) {
        wake_();
    }

    // Room is made for it as for a GGUF delegator (see acquire_router). The
    // experts nobody is using go first, then an MLX expert nobody is using,
    // while the machine's memory has no room for it beside them. Its
    // helper is out of the host's sight, but its weights are in the memory
    // the host asks after, and on a Mac that is the one memory every model
    // shares.
    const auto crowded = [&] {
        return (host_->expert_count() > 0 || runner_.running()) && !host_->fits_beside(router, runner_.running());
    };
    if (crowded()) {
        host_->release_experts(in_use());
        state_.set_resident(resident_now());
        if (crowded() && runner_.running() && !leases_.held(runner_.served().string())) {
            stop_runner();
        }
        show_loaded();
    }
    if (crowded()) {
        // Not a broken delegator. The models in use leave it no room for now,
        // and routing goes on keywords until they are let go.
        state_.set_delegator_problem({});
        state_.set_delegator_ready(true);
        return;
    }

    std::string error;
    const bool  loaded = mlx_delegator_.start(
        router.path,
        [this, &cancel] {
            return (cancel ? cancel() : cancel_.load(std::memory_order_relaxed))
                || !running_.load(std::memory_order_relaxed);
        },
        error);
    if (!loaded) {
        router_failed_for_ = error == "stopped" ? std::string() : router.path;
        state_.set_delegator_problem(error == "stopped" ? std::string() : error);
        state_.set_delegator_ready(true);
        return;
    }
    router_failed_for_.clear();
    state_.set_delegator_problem({});
    state_.set_delegator_ready(true);
    ++delegator_life_;   // its helper is new, and so is all it keeps
    unread_.store(true);
    show_loaded();
}

bool Engine::delegator_here() const {
    return host_->router() != nullptr || mlx_delegator_.serving(config().router.path);
}

void Engine::ensure_router(const CancelCallback& cancel) {
    if (config().router.model.empty() || delegator_here()) {
        return;  // keywords, which need nothing loaded, or already there
    }
    // Back to what was going on before the load, once it is done. Left
    // saying it was loading, a delegator choosing an expert read as a load
    // stuck at the end of its bar.
    const Snapshot before = state_.snapshot();
    load_router(cancel);
    state_.set_mood(before.mood, before.status);
    if (wake_) {
        wake_();
    }
}

void Engine::ready_delegator(const CancelCallback& cancel) {
    const ModelParams router = config().router;
    if (router.model.empty()) {
        load_router(cancel);   // nothing to load; says so on the delegator's row
        return;
    }
    if (mlx_delegator_.serving(router.path)) {
        return;  // in a process of its own, which has nowhere else to go
    }
    if (host_->router() != nullptr) {
        if (!host_->router_could_move(in_use(), runner_.running())) {
            return;  // already there
        }
        // On the processor for want of room, and the cards have it again,
        // or the expert in its way is quick to load back: to the cards,
        // where a route takes a fraction of the time. Now, while nobody is
        // waiting, rather than in front of the next route.
        release_router();
    }
    // A delegator that would not load the last time is not retried after
    // every prompt -- that is the same failure, on a loop. A prompt still
    // tries it (see ensure_router), and so does any change to which file it
    // is or what it runs on.
    if (router_failed_for_ == router.path) {
        return;
    }
    // Stop as well as `cancel`: a load the box's choice started is stopped by
    // either, and one after a prompt by Stop alone, as before.
    load_router([this, &cancel] {
        return (cancel && cancel()) || cancel_.load(std::memory_order_relaxed);
    });
    // load_router leaves the status saying it is loading; the work is over.
    state_.set_mood(Mood::Idle);
}

void Engine::settle() {
    if (!running_.load(std::memory_order_relaxed)) {
        return;
    }
    // A Stop pressed during the request that just ended was about that
    // request. Left set, it would stop this load the moment it began, and the
    // next prompt would be routed on keywords for no reason anybody could see.
    cancel_.store(false, std::memory_order_relaxed);
    // And a newer choice in the box stops it, as it stops a load for an
    // earlier choice. The delegator brought back after a prompt held the
    // cards an expert picked meanwhile wanted, and nothing could stop it.
    tidy_models(superseded(choices_.load()));
}

void Engine::tidy_models(const CancelCallback& cancel) {
    if (!running_.load(std::memory_order_relaxed)) {
        return;
    }
    const Snapshot before = state_.snapshot();
    const Config   config = this->config();
    // A newer choice in the box has a say of its own, so what this would
    // do for the choice it read is left to that one's.
    const auto overtaken = [&cancel] { return cancel && cancel(); };
    bool       picked    = false;
    {
        const std::lock_guard<std::mutex> host(host_mutex_);
        // Which expert is chosen, read under the models' lock. A choice made
        // before this took it is the one acted on, and one made after is
        // `cancel`'s. Read before, a choice made meanwhile went unseen, and
        // the delegator came back for the choice before it.
        //
        // With an expert chosen in the box nothing is routed: the delegator
        // would only take the chosen one's room, or with a provider's chosen,
        // be gigabytes loaded for nothing. So it is not brought back, kept
        // loaded or not, and one still here goes (see choose()).
        picked = seat_chosen();
        // On demand, the experts stay: the delegator comes back beside them
        // when there is room, and the host frees the ones nobody is using,
        // the least recently used first, only when there is not and it
        // cannot route from the processor instead (see acquire_router). They
        // all went here once, and a follow-up question to the same expert
        // loaded it again from the disk. One on another runtime stays on the
        // same terms.
        if (!picked) {
            const std::optional<ExpertId> was = host_->loaded_expert();
            ready_delegator(cancel);
            if (was && host_->loaded_expert() != was) {
                state_.set_seat(*was, SeatPhase::Dormant);
            }
            state_.set_resident(resident_now());
            show_loaded();
        }
    }
    // With an expert chosen, a delegator still here goes, between routes.
    // Not when the API server answers with it, though. The next request is
    // for it, and it goes only when the expert needs its room (see
    // make_room_for and clear_for).
    if (picked && !overtaken() && !serves_delegator(config)) {
        bool here = false;
        {
            const std::lock_guard<std::mutex> host(host_mutex_);
            here = delegator_here();
        }
        // Waited for only when it is here: a route could be using it, and
        // nothing else needs waiting on. Kept when a newer choice came while
        // it was waited for, since going back to the delegator brings it back.
        if (here) {
            release_router_between_routes(cancel);
        }
    }
    // Whatever the last request ended by saying -- "canceled", an error -- is
    // still the thing worth reading once the delegator is back.
    state_.set_mood(before.mood == Mood::Error ? Mood::Error : Mood::Idle, before.status);
    if (wake_) {
        wake_();
    }
}

void Engine::release_router_between_routes(const CancelCallback& stale) {
    // A route is a second or two; one that has said nothing for a minute is
    // one that will not, and is not waited for.
    const auto silent = [this] {
        const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now().time_since_epoch()).count();
        return now - routes_touched_ms_.load() > 60'000;
    };
    {
        std::unique_lock<std::mutex> lock(routes_mutex_);
        routes_done_.wait_for(lock, std::chrono::seconds(10),
                              [this, &silent] { return routes_open_.load() == 0 || silent(); });
    }
    const std::lock_guard<std::mutex> host(host_mutex_);
    // Asked under the lock, as whatever a newer reason loads is loaded
    // under it, so a delegator brought back meanwhile is not freed for an
    // old one.
    if (stale && stale()) {
        return;
    }
    if (silent()) {
        routes_open_.store(0);
    }
    if (routes_open_.load() == 0) {
        release_router();
    }
    // Otherwise a route is still using it: it stays, and the next prompt or
    // seat that wants the room frees it.
}

void Engine::clear_for(const ModelParams& params) {
    // What the API server answers with stays, and what it makes embeddings
    // with, since the next request is for one of them. A model of its from
    // the folder goes only for room, when this one's load needs it. The
    // delegator, when the server answers with that, goes only when this one
    // needs its room, as for a prompt to it (see make_room_for).
    const Config      config   = this->config();
    const std::string served   = kept_for_server(config);
    const std::string embedder = config.server.enabled ? embedder_file(config) : std::string();
    const bool        serving  = serves_delegator(config);
    // The delegator first, between routes: a turn already under way may be
    // in the middle of one, and is let finish it.
    bool delegating = false;
    {
        const std::lock_guard<std::mutex> host(host_mutex_);
        delegating = delegator_here() && (!serving || host_->needs_router_room(params, in_use()));
    }
    if (delegating) {
        release_router_between_routes();
    }
    const std::lock_guard<std::mutex> host(host_mutex_);
    // Every other expert nobody is using. The chosen one stays when it is
    // here already: unloading it only to load it again is the wait this is
    // here to save. A model in use stays until it is let go, as for Eject.
    const std::string     keep = params.remote() ? std::string() : params.path;
    const ModelHost::Keep busy = in_use();
    host_->release_experts([&busy, &keep, &served, &embedder](const std::string& path) {
        return (busy && busy(path)) || (!keep.empty() && path == keep) || (!served.empty() && path == served)
            || (!embedder.empty() && path == embedder);
    });
    // And the one on another runtime, unless it is the chosen one's, the API
    // server's, or in use.
    if (runner_.running() && runner_.served().string() != keep && runner_.served().string() != served
        && !leases_.held(runner_.served().string())) {
        stop_runner();
    }
    // The seats that were let go read as resting again (set_resident lights
    // only the one still here), and the panel says what is in memory.
    state_.set_resident(resident_now());
    show_loaded();
    if (wake_) {
        wake_();
    }
}

void Engine::make_room_for(const ModelParams& expert, const std::function<void()>& waiting) {
    if (config().routing.keep_delegator_loaded || expert.remote()) {
        return;
    }
    {
        // Freed only for an expert that needs its room. It went before every
        // expert once, and came back after every answer: a load of each for
        // every prompt, seven seconds of delegator on a card wired for one
        // lane on top of the expert's own, where the two fit side by side.
        const std::lock_guard<std::mutex> host(host_mutex_);
        const runner::Runner* runner = runner_of(expert);
        bool                  needed = false;
        if (runner != nullptr && runner_.runner() == runner && runner_.served() == expert.path) {
            return;   // up already, beside whatever is there
        }
        if (runner != nullptr && runner->source != runner::Source::BuiltIn && runner->source != runner::Source::Trainer) {
            // In a process of its own, and placed by what is free on the
            // cards as they are: what would go for it goes now, and the
            // delegator only when that was not enough.
            if (!delegator_here() || host_->router_on_processor() || expert.n_gpu_layers == 0) {
                return;
            }
            if (runner_.running() && !leases_.held(runner_.served().string())) {
                stop_runner();
            }
            needed = runner_place(*runner, expert).crowded();
            if (needed && host_->expert_count() > 0) {
                host_->release_experts(in_use());
                state_.set_resident(resident_now());
                show_loaded();
                needed = runner_place(*runner, expert).crowded();
            }
        } else {
            // An MLX delegator is a process the host cannot see into, so it is
            // asked as an MLX model in use is, whether the expert fits beside
            // it in the memory every model shares on a Mac.
            needed = mlx_delegator_.running() ? !host_->fits_beside(expert, true)
                                              : host_->needs_router_room(expert, in_use());
        }
        if (!needed) {
            return;
        }
    }
    if (waiting && routes_open_.load() > 0) {
        waiting();
    }
    release_router_between_routes();
}

void Engine::release_router() {
    // The orchestrator keeps the delegator's measured lean itself, by file,
    // so freeing the model costs the next load nothing but the load.
    host_->release_router();
    mlx_delegator_.stop();
    state_.set_delegator_ready(false);
    show_loaded();
}

namespace {

/// Whether a model loaded with `before` has to be loaded again to be `after`:
/// the settings baked in when it loads -- the file, its context, how it sits
/// on the cards -- not the ones handed to each request.
bool loads_differently(const ModelParams& before, const ModelParams& after) {
    return before.path != after.path || before.n_ctx != after.n_ctx
        || before.n_batch != after.n_batch || before.n_gpu_layers != after.n_gpu_layers
        || before.split_mode != after.split_mode || before.flash_attn != after.flash_attn;
}

/// Whether Settings, Hardware changed anything.
bool hardware_differs(const GpuConfig& before, const GpuConfig& after) {
    return before.mode != after.mode || before.priority != after.priority
        || before.main_gpu != after.main_gpu || before.gpu_only != after.gpu_only
        || before.vram_only != after.vram_only;
}

}  // namespace

void Engine::do_apply_config(Config config) {
    config.resolve_models();
    apply_gpu_policy(config);

    const std::lock_guard<std::mutex> host(host_mutex_);
    Config before;
    {
        const std::lock_guard<std::mutex> lock(config_mutex_);
        before  = config_;
        config_ = std::move(config);
        host_->set_gpu_config(config_.gpu);
        hub_.adopt(config_);
    }
    const Config current = this->config();

    // A loaded model keeps the cards and the context it was loaded with, so a
    // change to either -- in Settings, Hardware, or a seat's own loading
    // settings -- does nothing until it is loaded again. It is freed here and
    // the next prompt loads it the new way; otherwise a change would only
    // take effect after an Eject or a restart, which reads as one that did not
    // stick.
    const bool hardware = hardware_differs(before.gpu, current.gpu);
    bool       freed    = false;

    // Each resident expert whose seat now loads differently -- or was ejected
    // outright, which reads as an empty path and is the same answer: dropped,
    // rather than left resident and unreachable, or handed to the next prompt
    // loaded the old way. Every one, since several stay loaded while they
    // fit. Only what nobody is using: a model answering keeps its place
    // until it is let go, and the next to want it loads it the new way.
    //
    // The API server's model is not a seat's: it is what the server would
    // load now -- the model it serves, or the one it makes embeddings with --
    // and nothing once the server is off.
    const auto loaded_as = [](const Config& in, const ExpertId& id, const std::string& path) {
        if (id != kServerSeat) {
            return in.expert(id);
        }
        if (!in.server.enabled) {
            return ModelParams{};
        }
        const std::string apart = embedder_file(in);
        return !apart.empty() && apart == path ? file_params(in, apart) : served_params(in);
    };
    // A copy llama.cpp holds of a model another runtime runs now is no use to
    // anybody, but for embeddings, which are always llama.cpp's.
    const auto on_llama = [this](const ModelParams& params) {
        const runner::Runner* runner = runner_of(params);
        return runner == nullptr || runner->source == runner::Source::BuiltIn;
    };
    std::vector<std::string> stale;
    std::vector<ExpertId>    seats;
    for (const ModelHost::Held& held : host_->held()) {
        const std::string path = held.model->path();
        const ModelParams now  = loaded_as(current, held.id, path);
        if (now.path.empty() || hardware || loads_differently(loaded_as(before, held.id, path), now)
            || (path != embedder_file(current) && !on_llama(now))) {
            stale.push_back(held.model->path());
            seats.push_back(held.id);
        }
    }
    if (!stale.empty()) {
        const ModelHost::Keep busy = in_use();
        host_->release_experts([&busy, &stale](const std::string& path) {
            return (busy && busy(path)) || std::find(stale.begin(), stale.end(), path) == stale.end();
        });
        std::vector<ExpertId> still;
        for (const ModelHost::Held& held : host_->held()) {
            still.push_back(held.id);
        }
        for (const ExpertId& seat : seats) {
            if (std::find(still.begin(), still.end(), seat) == still.end()) {
                state_.set_seat(seat, SeatPhase::Dormant);
            }
        }
        state_.set_resident(resident_now());
        show_loaded();
        freed = true;
    }

    // The one on another runtime, likewise, and when it is another's to run
    // now. In use, it goes once it no longer is: see serve_on.
    if (runner_seat_ && runner_.running()) {
        const std::string path = runner_.served().string();
        const ModelParams now  = loaded_as(current, *runner_seat_, path);
        runner_stale_ = runner_stale_ || hardware || loads_differently(loaded_as(before, *runner_seat_, path), now)
                     || now.path != path || runner_of(now) != runner_.runner();
        if (runner_stale_ && !leases_.held(path)) {
            stop_runner();
            freed = true;
        }
    }

    // The delegator, likewise; a different one is loaded by the next prompt
    // that needs it.
    // An MLX one is a process of its own, which only another model moves.
    if ((host_->router() != nullptr && (hardware || loads_differently(before.router, current.router)))
        || (mlx_delegator_.running() && !mlx_delegator_.serving(current.router.path))) {
        release_router();
        freed = true;
    }
    if (before.router.path != current.router.path) {
        router_failed_for_.clear();
    }
    unread_.store(true);   // the roster may be another one
    // The delegator's context for the API server goes once the server no
    // longer answers with the delegator.
    if (!(current.server.enabled && current.server.model.empty() && current.server.provider.empty())) {
        host_->release_router_serving();
    }

    state_.configure_seats(current);
    state_.set_resident(resident_now());
    show_loaded();
    state_.set_mood(Mood::Idle, freed ? "settings applied: models load with them from the next prompt"
                                      : "settings applied");
}

void Engine::do_name_session(const Request& request) {
    // The orchestrator's: it asks the delegator, when there is one, and takes
    // the opening words of the first prompt when there is not. Without the
    // orchestrator there is no name, and the list shows that first prompt,
    // which is what it showed before there were names.
    std::string name;
    std::string error;
    if (wait_for_python(error)) {
        nlohmann::json asked{{"excerpt", request.prompt}, {"context", "chat"}};
        if (request.spare) {
            asked["spare"] = true;
        }
        try {
            name = orchestra_.call("name.session", asked).value("name", "");
        } catch (const std::exception&) {
            name.clear();
        }
    }
    // Said when there is none as well: whoever names old conversations one
    // at a time is waiting on it to ask for the next.
    const std::lock_guard<std::mutex> lock(written_mutex_);
    session_names_.push_back({request.session, request.root, std::move(name)});
}

void Engine::do_write_examples(const ExpertId& id) {
    const Config config = this->config();
    const std::optional<std::size_t> seat = config.roster.find(id);
    if (!seat) {
        return;  // ejected again before this ran, which is a perfectly good answer
    }
    const Expert expert = config.roster.at(*seat);
    if (!expert.examples.empty()) {
        return;  // already has them; this is not a rewrite
    }
    std::string error;
    if (!wait_for_python(error)) {
        return;  // the seat still routes on its blurb and keywords
    }

    state_.set_mood(Mood::Thinking, "writing examples for " + expert.name);
    if (wake_) {
        wake_();
    }
    std::vector<std::string> examples;
    try {
        const nlohmann::json out = orchestra_.call(
            "examples.write", {{"name", expert.name}, {"blurb", expert.blurb}, {"context", "chat"}});
        for (const nlohmann::json& one : out.value("examples", nlohmann::json::array())) {
            if (one.is_string()) {
                examples.push_back(one.get<std::string>());
            }
        }
    } catch (const std::exception&) {
        examples.clear();
    }
    state_.set_mood(Mood::Idle);
    if (examples.empty()) {
        // A small delegator can fail to follow the format, and that is not
        // worth a warning: the seat works, it is simply routed to by blurb and
        // keyword alone.
        return;
    }

    {
        const std::lock_guard<std::mutex> lock(written_mutex_);
        written_examples_.emplace_back(id, examples);
    }
    // Folded into the engine's own copy as well, so the next prompt is routed
    // with them: the window's copy is updated when it drains the outbox, and
    // waiting for that round trip would route the first prompt without them.
    Expert updated = expert;
    updated.examples = std::move(examples);
    {
        const std::lock_guard<std::mutex> lock(config_mutex_);
        config_.roster.update(id, updated);
    }
    unread_.store(true);
}

void Engine::prepare_orchestrator() {
    if (!lab::python::installed()) {
        return;
    }
    std::string error;
    orchestra_.start(error);
}

bool Engine::wait_for_python(std::string& error, const CancelCallback& cancel) {
    if (lab::python::installed()) {
        return true;
    }
    // Being fetched as Crucible starts (see the window's setup): a prompt sent
    // in the first minute of a new install waits for it rather than failing.
    if (lab::python::installing()) {
        state_.set_mood(Mood::Loading, "getting ready: downloading Crucible's Python");
        if (wake_) {
            wake_();
        }
        while (lab::python::installing() && !lab::python::installed()) {
            if ((cancel ? cancel() : cancel_.load(std::memory_order_relaxed))
                || !running_.load(std::memory_order_relaxed)) {
                error = "stopped";
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
        if (lab::python::installed()) {
            return true;
        }
    }
    error = "Routing and the chat run on Crucible's own Python, which is not installed. It is "
            "downloaded when Crucible starts: check the connection and restart Crucible, "
            "or run crucible --install-python.";
    return false;
}

nlohmann::json Engine::routing_request(const Config& config, const std::string& prompt,
                                       const std::optional<ExpertId>& pinned) {
    using json = nlohmann::json;
    json roster = json::array();
    json seats  = json::object();
    for (const Expert& expert : config.roster.experts()) {
        roster.push_back(json{{"id", expert.id}, {"name", expert.name}, {"tag", expert.tag},
                              {"blurb", expert.blurb}, {"keywords", expert.keywords},
                              {"examples", expert.examples}});
        // Whether the seat can answer: a prompt is not routed to one with no
        // model, and the next step of one is handed only to a seat that can.
        seats[expert.id] = json{{"model", config.has_expert(expert.id)}};
    }
    return json{
        {"prompt", prompt},
        {"pinned", pinned ? *pinned : std::string()},
        {"roster", roster},
        {"seats", seats},
        {"routing", {{"min_confidence", config.routing.min_confidence},
                     {"default_expert", config.routing.default_expert}}},
    };
}

CancelCallback Engine::cancel_for(const nlohmann::json& params) const {
    // Whichever Stop it heeds, it also stops when the orchestrator that asked
    // has gone: nobody is left to read the answer. See Link::ended.
    const std::uint64_t asker   = orchestra::Link::asker();
    const std::string   context = params.value("context", std::string());
    if (context == "bench") {
        return [this, asker] {
            return bench_stop_.load(std::memory_order_relaxed) || !running_.load(std::memory_order_relaxed)
                || orchestra_.ended(asker);
        };
    }
    // Reading ahead for a route nobody has asked for yet stops for all that
    // does not want one: an expert picked in the box or by name, an Eject, a
    // benchmark, a request to the API server. What it reads for a step to be
    // handed on, a prompt has no use for either. Once stopped it stays so, or
    // a score cut short would be handed back as one that could not be worked
    // out.
    if (context == "warm") {
        const bool step = params.value("step", false);
        return [this, asker, step, stopped = std::make_shared<std::atomic<bool>>(false)] {
            if (!stopped->load(std::memory_order_relaxed)
                && (warm_off_.load(std::memory_order_relaxed) || (step && is_busy()) || serving_.load() > 0
                    || benching() || seat_chosen() || !running_.load(std::memory_order_relaxed)
                    || orchestra_.ended(asker))) {
                stopped->store(true, std::memory_order_relaxed);
            }
            return stopped->load(std::memory_order_relaxed);
        };
    }
    return [this, asker] {
        return cancel_.load(std::memory_order_relaxed) || !running_.load(std::memory_order_relaxed)
            || orchestra_.ended(asker);
    };
}

nlohmann::json Engine::serve_mlx_delegator(const std::string& method, const nlohmann::json& params,
                                           const CancelCallback& cancel) {
    using json = nlohmann::json;
    const auto conversation = [&params](std::vector<ChatMessage> messages) {
        for (const json& one : params.value("messages", json::array())) {
            messages.push_back({one.value("role", "user"), one.value("content", "")});
        }
        return messages;
    };
    std::string error;
    if (method == "delegator.format") {
        std::string text = mlx_delegator_.format(conversation({}), error, cancel);
        if (!error.empty()) {
            throw std::runtime_error(error);
        }
        return json{{"text", std::move(text)}};
    }
    if (method == "delegator.score") {
        std::vector<std::string> labels;
        for (const json& one : params.value("labels", json::array())) {
            labels.push_back(one.is_string() ? one.get<std::string>() : std::string());
        }
        // Cut to the delegator's context as a GGUF's prompt is, so the two
        // read the same part of a prompt too long for it.
        const bool cancelable = params.value("cancelable", true);
        const std::vector<float> scores =
            mlx_delegator_.score(params.value("prompt", ""), labels, params.value("prefix", ""),
                                 config().router.n_ctx, cancelable ? cancel : CancelCallback{});
        json out = json::array();
        for (const float score : scores) {
            out.push_back(score <= kUnscored ? json(nullptr) : json(score));
        }
        return json{{"scores", out}, {"canceled", cancelable && cancel()}};
    }
    // delegator.generate, written as a GGUF delegator writes it. A reasoning
    // model is asked for little thinking and given room for it, and its
    // thinking is left out of the answer.
    const bool effort = mlx_delegator_.takes_effort();
    std::vector<ChatMessage> start;
    if (effort) {
        start.push_back({"system", "Reasoning: low"});
    }
    const std::string prompt = mlx_delegator_.format(conversation(std::move(start)), error, cancel);
    if (!error.empty()) {
        if (cancel && cancel()) {
            return json{{"text", ""}};   // stopped before its first word
        }
        throw std::runtime_error(error);
    }
    int max_tokens = params.value("max_tokens", 64);
    if (effort) {
        max_tokens = std::max(max_tokens, 512);
    }
    const std::string written =
        mlx_delegator_.generate(prompt, max_tokens, params.value("temperature", 0.2F), cancel, error);
    if (!error.empty() && !(cancel && cancel())) {
        throw std::runtime_error(error);
    }
    ResponseFilter filter;
    std::string    reply = filter.feed(written).answer;
    reply += filter.flush().answer;
    return json{{"text", reply}};
}

nlohmann::json Engine::serve(const std::string& method, const nlohmann::json& params) {
    using json = nlohmann::json;
    const CancelCallback cancel = cancel_for(params);

    // --- the delegator -----------------------------------------------------
    //
    // Under the host's lock throughout. With the delegator on demand it is
    // freed for an expert, and a score halfway through it would be reading
    // memory that had gone; a score takes a fraction of a second, and a load
    // waiting that long behind it costs nothing anyone can see.
    const auto now_ms = [] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    // Whether it is asked ahead of any route: then the delegator is not
    // loaded for it, and a prompt on its way ends it after this answer.
    const bool warming = params.value("context", std::string()) == "warm";
    // A switch the orchestrator set, or `otherwise` when it set none.
    const auto said = [&params](const char* key, bool otherwise) {
        const auto found = params.find(key);
        return found != params.end() && found->is_boolean() ? found->get<bool>() : otherwise;
    };
    if (method == "delegator.ready") {
        // Something that can do without it -- a conversation's name -- does
        // not load it while an expert is chosen in the box, kept loaded or
        // not: over a local expert it would take that expert's room (see
        // choose()), and beside a provider's it is gigabytes read for three
        // words. The opening words name the chat instead. And what says
        // "load": false, an old conversation named in passing, uses it only
        // if it is here.
        const bool spare = (said("optional", false) && seat_chosen()) || !said("load", true);
        const std::lock_guard<std::mutex> host(host_mutex_);
        if (!spare) {
            ensure_router(cancel);
        }
        const bool loaded = delegator_here();
        // A route has begun: see routes_open_. Closed by delegator.done.
        routes_open_.fetch_add(1);
        routes_touched_ms_.store(now_ms());
        return json{{"available", loaded},
                    {"path", loaded ? config().router.path : std::string()},
                    // Which life of the delegator this is. One loaded with
                    // what the last had read is still in the same.
                    {"life", delegator_life_}};
    }
    if (method == "delegator.done") {
        {
            const std::lock_guard<std::mutex> host(host_mutex_);
            if (routes_open_.load() > 0) {
                routes_open_.fetch_sub(1);
            }
        }
        { const std::lock_guard<std::mutex> lock(routes_mutex_); }
        routes_done_.notify_all();
        return json::object();
    }
    if (method.rfind("delegator.", 0) == 0) {
        routes_touched_ms_.store(now_ms());
    }
    if (method == "delegator.generate") {
        // A few words of writing -- a conversation's name, an expert's
        // examples. A reasoning model thinks first: its thinking is filtered
        // out, it is given room for it, and asked for as little of it as it
        // takes.
        const std::lock_guard<std::mutex> host(host_mutex_);
        if (said("load", true)) {
            ensure_router(cancel);   // freed since delegator.ready by somebody who could not wait
        }
        if (mlx_delegator_.running()) {
            return serve_mlx_delegator(method, params, cancel);
        }
        LoadedModel* model = host_->router();
        if (model == nullptr) {
            throw std::runtime_error("the delegator is not loaded");
        }
        std::vector<ChatMessage> messages;
        for (const json& one : params.value("messages", json::array())) {
            messages.push_back({one.value("role", "user"), one.value("content", "")});
        }
        ModelParams asked = config().router;
        asked.temperature = params.value("temperature", 0.2F);
        asked.max_tokens  = params.value("max_tokens", 64);
        if (model->takes_effort()) {
            asked.max_tokens = std::max(asked.max_tokens, 512);   // its thinking comes first
        }
        std::string    reply;
        ResponseFilter filter;   // a thinking block or a harmony channel is not the answer
        ChatSink       sink;
        sink.on_text = [&](std::string_view chunk) { reply += filter.feed(chunk).answer; };
        sink.cancel  = cancel;
        model->chat(ChatRequest{messages, asked, "low"}, sink);
        reply += filter.flush().answer;
        return json{{"text", reply}};
    }
    if (method == "delegator.format" || method == "delegator.score") {
        const std::lock_guard<std::mutex> host(host_mutex_);
        if (!warming) {
            ensure_router(cancel);   // freed since delegator.ready by somebody who could not wait
        }
        if (mlx_delegator_.running()) {
            json out = serve_mlx_delegator(method, params, cancel);
            if (warming && is_busy()) {
                out["canceled"] = true;
            }
            return out;
        }
        LoadedModel* model = host_->router();
        if (model == nullptr) {
            throw std::runtime_error("the delegator is not loaded");
        }
        if (method == "delegator.format") {
            std::vector<ChatMessage> messages;
            for (const json& one : params.value("messages", json::array())) {
                messages.push_back({one.value("role", "user"), one.value("content", "")});
            }
            return json{{"text", model->format_chat(messages, true)}};
        }
        std::vector<std::string> labels;
        for (const json& one : params.value("labels", json::array())) {
            labels.push_back(one.is_string() ? one.get<std::string>() : std::string());
        }
        const bool cancelable = params.value("cancelable", true);
        const std::vector<float> scores =
            model->score_labels(params.value("prompt", ""), labels, cancelable ? cancel : CancelCallback{},
                                params.value("prefix", ""));
        json out = json::array();
        for (const float score : scores) {
            out.push_back(score <= kUnscored ? json(nullptr) : json(score));
        }
        return json{{"scores", out}, {"canceled", (cancelable && cancel()) || (warming && is_busy())}};
    }

    // --- the switches the window sets ---------------------------------------
    if (method == "engine.flags") {
        return json{{"cancel", cancel_.load(std::memory_order_relaxed)},
                    {"running", running_.load(std::memory_order_relaxed)},
                    {"auto_edits", auto_edits_.load(std::memory_order_relaxed)}};
    }
    if (method == "mood") {
        const std::string mood = params.value("mood", "idle");
        const Mood as = mood == "thinking" ? Mood::Thinking
                      : mood == "loading"  ? Mood::Loading
                      : mood == "routing"  ? Mood::Routing
                      : mood == "error"    ? Mood::Error
                                           : Mood::Idle;
        state_.set_mood(as, params.value("text", ""));
        if (params.contains("linked")) {
            const json& linked = params["linked"];
            state_.set_linked(linked.is_string() && !linked.get<std::string>().empty()
                                  ? std::optional<ExpertId>(linked.get<std::string>())
                                  : std::nullopt);
        }
        if (wake_) {
            wake_();
        }
        return json::object();
    }

    if (method.rfind("bench.", 0) == 0) {
        return serve_bench(method, params);
    }
    if (method.rfind("turn.", 0) == 0) {
        return serve_turn(method, params);
    }
    if (method == "tools.parse") {
        return parse_reply(params);
    }
    if (method == "tools.native") {
        // A call a model made in its own format, as the workshop runs one. A
        // search goes its own way, as it does from a SEARCH line.
        std::string why;
        const std::optional<tools::ToolCall> call = tools::call_from_native(
            params.value("name", std::string()), params.value("arguments", std::string()), why);
        if (!call) {
            return nlohmann::json{{"call", nullptr}, {"error", why}, {"attempted", "none"}, {"search", ""}};
        }
        if (call->kind == tools::ToolKind::Search) {
            return nlohmann::json{{"call", nullptr}, {"attempted", "none"}, {"search", call->argument}};
        }
        return nlohmann::json{{"call", {{"kind", std::string(tools::tool_kind_name(call->kind))},
                                        {"argument", call->argument},
                                        {"content", call->content},
                                        {"shell", call->shell},
                                        {"unrun", call->unrun}}},
                              {"attempted", "none"},
                              {"search", ""}};
    }
    throw std::runtime_error("the core has no method " + method);
}

Engine::HeldModel Engine::hold_model(const ExpertId& id, const ModelParams& params,
                                     const std::string& name, const CancelCallback& cancel,
                                     long& load_ms, std::string& error,
                                     const std::function<void()>& waiting) {
    load_ms = 0;
    if (params.remote()) {
        // Nothing to swap and nothing to hold. Whatever is resident stays
        // resident: it costs nothing to leave, and the next prompt may well
        // be for it.
        HeldModel held;
        held.model = hub_.model(params, error);
        return held;
    }
    // llama.cpp says some of what is wrong with a file by throwing. A load
    // that did left its seat drawn as loading for good, and took the turn
    // down with it. It is a load that failed like any other, with a reason,
    // and the next expert can take the prompt.
    const auto started = Clock::now();
    try {
        return hold_local(id, params, name, cancel, load_ms, error, waiting);
    } catch (const std::exception& e) {
        error = e.what();
    } catch (...) {
        error = "it could not be read";
    }
    load_ms = ms_since(started);
    rest_seat(id, params);
    const std::lock_guard<std::mutex> host(host_mutex_);
    state_.set_resident(resident_now());
    show_loaded();
    return HeldModel{};
}

Engine::HeldModel Engine::hold_local(const ExpertId& id, const ModelParams& params,
                                     const std::string& name, const CancelCallback& cancel,
                                     long& load_ms, std::string& error,
                                     const std::function<void()>& waiting) {
    HeldModel held;
    bool      told = false;   // whether the status line has said it is waiting
    for (;;) {
        bool                crowded = false;
        const std::uint64_t since   = leases_.releases();
        {
            const std::lock_guard<std::mutex> host(host_mutex_);
            const runner::Runner* runner = runner_of(params);
            ChatModel*            model  = nullptr;
            if (runner == nullptr) {
                error = "nothing here runs " + std::filesystem::path(params.path).filename().string();
            } else if (runner->source == runner::Source::BuiltIn) {
                model = load_gguf(id, params, name, cancel, load_ms, error, crowded);
            } else {
                model = serve_on(*runner, id, params, name, cancel, load_ms, error, crowded);
            }
            if (model != nullptr) {
                // Leased before the lock is let go, or another seat could
                // free it in between.
                held.model = model;
                held.lease = leases_.take(params.path);
                return held;
            }
        }
        if (!crowded) {
            return held;   // a real failure, or a stop, said in `error`
        }
        // The models in use leave no room. Wait for one of them to be let
        // go, rather than pull it out from under whoever is using it.
        if (!told) {
            told = true;
            state_.set_seat(id, SeatPhase::Loading, -1.0F);
            state_.set_mood(Mood::Loading, name + " is waiting for memory another model is using");
            if (wake_) {
                wake_();
            }
            if (waiting) {
                waiting();
            }
        }
        if (!leases_.wait_for_release(cancel, since) && cancel && cancel()) {
            rest_seat(id, params);
            error = "stopped";
            return held;
        }
        error.clear();
    }
}

const runner::Runner* Engine::runner_of(const ModelParams& params) const {
    return runner::choose_for(params.path, params.runtime, config().runtimes);
}

int Engine::runner_context(const ModelParams& params) {
    // What the expert is set to, and no more than its model was made for:
    // asked for more, one runtime does not start and another ends the chat
    // where the model does.
    const std::uint64_t most = runner::context_limit(params.path);
    return most > 0 && most < static_cast<std::uint64_t>(std::max(params.n_ctx, 0)) ? static_cast<int>(most) : params.n_ctx;
}

std::uint64_t Engine::runner_bytes(const runner::Runner& runner, const ModelParams& params) {
    // A GGUF's from its header, the way llama.cpp would hold it, and room to
    // work in. A folder's from its weights and what its config says a token
    // of context takes.
    if (runner::format_of(params.path) == runner::Format::Gguf) {
        return ModelHost::estimate_bytes(params) + (std::uint64_t{700} << 20);
    }
    const std::uint64_t held = runner::model_bytes(params.path)
                             + runner::detail::context_bytes_per_token(params.path)
                                   * static_cast<std::uint64_t>(std::max(runner_context(params), 0));
    return held + held / 10 + (std::uint64_t{runner.card_only ? 2000U : 1000U} << 20);
}

runner::Placement Engine::runner_place(const runner::Runner& runner, const ModelParams& params) const {
    // The machine-wide settings about cards hold here as well: one card
    // alone, or an order to fill them in.
    const GpuConfig                  gpu   = config().gpu;
    const std::vector<ComputeDevice> found = gpu_devices();
    const auto slot = [&found](int index) {
        const auto at = std::find_if(found.begin(), found.end(),
                                     [index](const ComputeDevice& one) { return one.index == index; });
        return at == found.end() ? std::string() : at->device_id;
    };
    std::vector<std::string> first;
    if (gpu.mode == "single") {
        first.push_back(slot(gpu.main_gpu));
    } else if (gpu.mode == "priority") {
        for (const int index : gpu.priority) {
            first.push_back(slot(index));
        }
    }
    std::vector<runner::Card> cards = runner::cards_here(first);
    if (gpu.mode == "single" && cards.size() > 1 && !first.front().empty()) {
        cards.resize(1);   // and no other, where the runtime cannot use that one
    }
    return runner::place(runner_bytes(runner, params), runner::usable(runner, std::move(cards)), runner.divides);
}

ChatModel* Engine::serve_on(const runner::Runner& runner, const ExpertId& id, const ModelParams& params,
                            const std::string& name, const CancelCallback& cancel, long& load_ms,
                            std::string& error, bool& crowded) {
    // A runtime of its own, in a process of its own: see runner/server.hpp.
    const std::string   what(runner.name);
    runner::Server::Ask ask;
    ask.runner  = &runner;
    ask.model   = params.path;
    ask.context = runner_context(params);
    if (runner_stale_ && !leases_.held(runner_.served().string())) {
        stop_runner();   // started before a setting it was started with changed
    }
    if (!runner_.serving(ask)) {
        // One of them at a time: the one there may go only when nobody is
        // using its model.
        if (runner_.running() && leases_.held(runner_.served().string())) {
            crowded = true;
            return nullptr;
        }
        std::string why = runner::unavailable(runner);
        why             = why.empty() ? runner::refusal(runner, runner::quant_method(params.path)) : why;
        if (!why.empty()) {
            error = why;
            return nullptr;
        }
        stop_runner();
        if (runner.source == runner::Source::Trainer) {
            // MLX, in the memory every model on a Mac shares. The GGUF experts
            // nobody is using go, and one that is in use stays when the
            // machine has the room for both.
            host_->release_experts(in_use());
            if (host_->expert_count() > 0 && !host_->fits_beside(params)) {
                crowded = true;
                return nullptr;
            }
        } else if (params.n_gpu_layers != 0) {
            // The GGUF experts stay while the cards have room for this one
            // beside them. Then the ones nobody is using go.
            runner::Placement place = runner_place(runner, params);
            if (place.crowded() && host_->expert_count() > 0) {
                host_->release_experts(in_use());
                place = runner_place(runner, params);
            }
            if (place.crowded() && host_->expert_count() > 0) {
                crowded = true;
                return nullptr;
            }
            if (place.crowded() && !runner.divides) {
                const runner::Card& card = place.cards.front();
                error = what + " needs " + name + " whole on one card, about "
                      + format::bytes(runner_bytes(runner, params)) + ". " + card.name + " has "
                      + format::bytes(place.ever ? card.free : card.total) + (place.ever ? " free" : "");
                return nullptr;
            }
            ask.cards = place.cards;
        }
        if (ask.cards.empty() && runner.card_only) {
            const bool another = params.n_gpu_layers != 0 && !runner::usable(runner, runner::cards_here()).empty();
            error = what + (another ? " does not run on the one card chosen under Settings, Hardware"
                                    : " runs on a graphics card and not on the processor");
            return nullptr;
        }
        if (ask.cards.empty() && runner.source != runner::Source::Trainer) {
            // On the processor, in the memory the experts there are in.
            std::uint64_t used  = 0;
            std::uint64_t total = 0;
            if (util::system_memory(used, total) && used + runner_bytes(runner, params) > total / 10 * 9) {
                host_->release_experts(in_use());
            }
        }
        state_.set_resident(resident_now());
        show_loaded();
        const auto started = Clock::now();
        // A spinner rather than a figure: none of them says how far along it
        // is, and a percentage that is not measuring anything is worse than
        // none.
        state_.set_seat(id, SeatPhase::Loading, -1.0F);
        const std::optional<runner::Installed> here = runner::installed(runner.id);
        const bool first = runner.slow_first && !ask.cards.empty() && here && !here->proven;
        state_.set_mood(Mood::Loading, first ? "setting up " + what + " for this card, a minute or two"
                                             : "starting " + name + " on " + what);
        if (wake_) {
            wake_();
        }
        const bool serving = runner_.serve(ask, cancel, error);
        load_ms            = ms_since(started);
        if (!serving) {
            rest_seat(id, params);
            return nullptr;
        }
    }
    runner_seat_ = id;
    runner_last_ = true;
    state_.set_resident(id);
    show_loaded();
    state_.set_seat(id, SeatPhase::Dormant);
    if (wake_) {
        wake_();
    }
    remote::Hub::LocalServer served;
    served.base_url       = runner_.base_url();
    served.id             = runner.id;
    served.name           = what;
    served.model_name     = runner_.model_name();
    served.model          = params.path;
    served.context_tokens = ask.context;
    served.wants_limit    = runner.wants_limit;
    served.plain_sampling = runner.plain_sampling;
    served.off_is_none    = runner.off_is_none;
    served.same_lots      = runner.same_lots;
    served.counts         = std::string(runner.counts);
    served.tools          = runner_.reads_calls();
    served.lines          = runner_.wants_lines();
    return hub_.local_server(served);
}

std::string Engine::runner_failure(const ExpertId& id, std::string error) {
    // Looked at without waiting: a load on another thread holds the host,
    // and this is only for a better sentence.
    const std::unique_lock<std::mutex> host(host_mutex_, std::try_to_lock);
    if (!host.owns_lock() || runner_seat_ != id) {
        return error;
    }
    const std::optional<std::string> ended = runner_.ended();
    if (!ended) {
        return error;
    }
    return *ended;
}

ChatModel* Engine::load_gguf(const ExpertId& id, const ModelParams& params, const std::string& name,
                             const CancelCallback& cancel, long& load_ms, std::string& error,
                             bool& crowded) {
    // A model on another runtime stays beside this one where both fit. Where
    // they do not, one nobody is using goes, after the GGUF experts nobody is
    // using, which are quicker to load back; and one somebody is using is
    // waited for, as an expert in use is. acquire_expert asks, once it has
    // freed what nobody is using.

    // As acquire_expert will find it, not by which seat was asked for last.
    // A copy with less room than this asks for is loaded again, and that
    // was a load with no ring, no "swapping in" and no time to it.
    const bool already_resident = host_->resident_for(id, params, in_use());
    const auto load_start       = Clock::now();
    if (!already_resident) {
        state_.set_seat(id, SeatPhase::Loading, 0.0F);
        state_.set_mood(Mood::Loading, "swapping in " + name);
        if (wake_) {
            wake_();
        }
    }

    // acquire_expert frees whoever nobody is using before loading the next,
    // which is the whole memory argument for the design: with one seat at a
    // time the peak is the larger of the two experts, never their sum.
    const auto progress = [this, &id](float part) {
        state_.set_seat_progress(id, part);
        if (wake_) {
            wake_();
        }
    };
    LoadedModel* model = host_->acquire_expert(id, params, progress, cancel, error, in_use(), &crowded, runner_.running());
    if (model == nullptr && crowded && runner_.running() && !leases_.held(runner_.served().string())) {
        stop_runner();
        crowded = false;
        error.clear();
        model = host_->acquire_expert(id, params, progress, cancel, error, in_use(), &crowded, false);
    }
    load_ms = already_resident ? 0 : ms_since(load_start);
    if (model == nullptr) {
        rest_seat(id, params);
        state_.set_resident(resident_now());
        show_loaded();
        return nullptr;
    }
    runner_last_ = false;
    state_.set_resident(id);
    show_loaded();
    if (wake_) {
        wake_();
    }
    return model;
}

}  // namespace crucible
