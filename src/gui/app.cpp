// SPDX-License-Identifier: MIT
//
// The session: everything Crucible is, apart from what draws it.
//
// Config, engine, trust, the session store, which project is open and what is
// allowed to happen to it. The interface lives in window.cpp and reaches all
// of it through api::Surface rather than through these members, which is what
// lets a second interface -- the Python orchestrator, a test harness -- exist
// without this file knowing.
#include "app.hpp"
#include "crash.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <system_error>
#include <thread>
#include <utility>



#include "crucible/app/starter.hpp"
#include "crucible/config/paths.hpp"
#include "crucible/llm/prices.hpp"
#include "crucible/runtime/backend.hpp"
#include "crucible/runtime/llama_versions.hpp"
#include "crucible/lab/mlx_runtime.hpp"
#include "crucible/runner/installs.hpp"
#include "crucible/util/http.hpp"
#include "crucible/util/log.hpp"
#include "crucible/util/platform.hpp"
#include "crucible/util/subprocess.hpp"

namespace crucible::gui {

namespace {

std::string read_config_file() {
    std::ifstream in(paths::config_file(), std::ios::binary);
    return in ? std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()) : std::string();
}

}  // namespace

// ---------------------------------------------------------------------------
// Lifetime
// ---------------------------------------------------------------------------

App::App(Config config, std::vector<std::string> warnings, bool skip_trust)
    : config_(std::move(config)),
      trust_(paths::trust_file()),
      skip_trust_(skip_trust) {
    // What the config file's reader had to say about it: a number clamped, a
    // seat pointed at a provider that is not there. Shown rather than logged,
    // because the person who can fix it is the one looking at the window.
    for (std::string& warning : warnings) {
        state_.add_notice(std::move(warning));
    }
    // A crash the last run recorded, pointed at once.
    if (const std::string crashed = crash::since_last_start(paths::data_dir() / "crash.log");
        !crashed.empty()) {
        state_.add_notice(crashed);
    }
    // The runtime chosen is not the one this is: the launcher said why.
    if (const char* passed = std::getenv("CRUCIBLE_RUNTIME_PASSED_OVER"); passed != nullptr && *passed != '\0') {
        state_.add_notice(std::string(passed) + ": back on llama.cpp " + llama_versions::running_tag());
    }

    state_.configure_seats(config_);
    config_on_disk_ = read_config_file();
    {
        std::error_code stamped;
        config_stamp_ = std::filesystem::last_write_time(paths::config_file(), stamped);
    }

    // What a condense going when Crucible last closed left half written in
    // the models folder: gigabytes, and nothing else will remove them.
    lab::remove_unfinished();

    // Poked whenever the engine's state moves. Nothing is listening until
    // run() opens a window and says what a poke should do.
    engine_ = std::make_unique<Engine>(config_, state_, [this] { wake(); });
    // No project, so no root. The root is the permission an expert acts
    // under, and there is nothing to act on yet: a WRITE in this state is
    // refused, which is the right answer to "before you opened one".
    engine_->set_project({});
}


std::filesystem::path App::project_root() const {
    return store_ ? store_->project().root : std::filesystem::path{};
}

std::filesystem::path App::project_dir() const {
    return store_ ? store_->project().dir : std::filesystem::path{};
}

std::filesystem::path App::pending_trust() const {
    return pending_trust_ ? *pending_trust_ : std::filesystem::path{};
}

App::~App() {
    // Whatever is waiting on the network stops waiting. An errand in the pool
    // may be mid-request, and the pool's destructor joins it: without this,
    // closing the window could take as long as somebody's server takes to
    // time out.
    util::http::shut_down();
    util::stop_runs();
    setup_.stop();
    if (engine_) {
        engine_->stop();
    }
}

void App::say(std::string message) {
    // Into the engine's state rather than a list of this object's own, so it
    // reaches the page by the one route everything else does. The list this
    // replaced was written to faithfully and read by nothing.
    state_.add_notice(std::move(message));
    wake();
}

void App::wake() {
    const std::lock_guard<std::mutex> lock(wake_mutex_);
    if (wake_) {
        wake_();
    }
}

void App::set_wake(std::function<void()> wake) {
    const std::lock_guard<std::mutex> lock(wake_mutex_);
    wake_ = std::move(wake);
}

std::string App::apply_config(Config edited) {
    // The same path a change made anywhere else takes, so two callers cannot
    // apply one differently.
    update_config([&edited](Config& live) { live = std::move(edited); });
    return {};
}

void App::housekeeping() {
    // Each by its name, so that one that holds the window up is known by it
    // (util/log.hpp).
    const auto job = [this](const char* name, void (App::*work)()) {
        const log::Watch watch(name);
        (this->*work)();
    };
    job("following the config file", &App::follow_config_file);
    job("keeping the chat", &App::persist_session);
    job("naming the chat", &App::name_sessions);
    job("naming an old chat", &App::name_old_session);
    job("seating the first model", &App::absorb_starter_model);
    job("taking written examples", &App::absorb_written_examples);
    job("taking a finished run", &App::absorb_finished_run);
    job("taking a finished build", &App::absorb_finished_build);
    job("the update check", &App::collect_update_check);
    job("the runtimes' check", &App::keep_runtimes_current);
}

void App::keep_runtimes_current() {
    // A newer llama.cpp the daily update fetched and chose, said once.
    if (const llama_versions::Fetching fetch = llama_versions::fetching();
        fetch.automatic && !fetch.ready.empty() && fetch.ready != runtime_announced_) {
        runtime_announced_ = fetch.ready;
        say("llama.cpp " + fetch.ready + " is in: Crucible runs on it from the next start");
    }
    // Once a day, and only when asked to: the box in Settings, Runtimes. Not
    // where nothing is to be fetched on its own (CRUCIBLE_NO_SETUP, as Setup).
    const auto  now      = std::chrono::steady_clock::now();
    const char* no_setup = std::getenv("CRUCIBLE_NO_SETUP");
    if (!config_.ui.runtime_updates || (no_setup != nullptr && *no_setup != '\0' && std::string(no_setup) != "0")
        || runtime_checking_.exchange(true)) {
        return;
    }
    if (runtime_checked_ != std::chrono::steady_clock::time_point{}
        && now - runtime_checked_ < std::chrono::hours(24)) {
        runtime_checking_ = false;
        return;
    }
    runtime_checked_ = now;
    workers_.post([this] {
        std::string error;
        llama_versions::tidy();
        if (llama_versions::refresh_releases(error)) {
            if (const std::string newer = llama_versions::newer_than_here(); !newer.empty()) {
                llama_versions::start_fetch(newer, /*automatic=*/true);
            }
        }
        // MLX's packages, where there are any: the same box keeps them current.
        if (lab::mlx::versions().present && lab::mlx::check(error) && lab::mlx::update_available()) {
            lab::mlx::start_update();
        }
        // And the ones chosen beside them, each from whoever makes it.
        runner::update_all();
        runtime_checking_ = false;
    });
}

void App::absorb_finished_run() {
    const lab::RunProgress run = trainer_.progress();
    if (run.phase != lab::RunProgress::Phase::Done || run.recipe_id.empty()) {
        if (run.running()) {
            run_absorbed_.clear();   // a new run, so its ending is news again
        }
        return;
    }
    if (run.recipe_id == run_absorbed_) {
        return;
    }
    run_absorbed_ = run.recipe_id;

    for (lab::Recipe recipe : lab::saved_recipes()) {
        if (recipe.id != run.recipe_id || !lab::record_result(run, recipe)) {
            continue;
        }
        const char* did = recipe.method == lab::Method::Condense ? " finished condensing" : " finished training";
        std::string error;
        if (lab::save(recipe, error)) {
            say(recipe.name + did + " and is ready to test");
        } else {
            say(recipe.name + did + ", but the recipe could not be updated: " + error);
        }
    }
}

void App::absorb_finished_build() {
    const BuildProgress build = runtime_builder_.progress();
    if (build.phase != BuildProgress::Phase::Done || !build.error.empty()) {
        // Reset on anything else, so the next build reports itself too.
        build_absorbed_ = false;
        return;
    }
    if (build_absorbed_) {
        return;
    }
    build_absorbed_ = true;

    // Setup installs runtimes through the same builder, and moves the models
    // onto the new hardware itself once they are in: one reload, not one per
    // runtime and another after.
    if (setup_.running()) {
        return;
    }

    // A model picks its devices when it loads and keeps them. Dropping what
    // is loaded is what puts the next prompt on the new hardware.
    engine_->reload_models();
    say(std::string(backend_info(build.kind).name)
        + " is ready: models use it from the next prompt");
}

void App::update_config(const std::function<void(Config&)>& change) {
    const bool   prereleases = config_.ui.prereleases;
    const Config before      = config_;
    change(config_);
    // What another Crucible saved since this one last looked goes in with
    // it. Written whole over the file, it would otherwise be undone.
    if (const std::string saved = read_config_file(); !saved.empty() && saved != config_on_disk_) {
        if (std::optional<Config> merged = merge_saved_config(before, config_, saved)) {
            config_ = std::move(*merged);
        }
    }
    config_.resolve_models();
    state_.configure_seats(config_);
    if (!save_config(config_)) {
        say("could not write " + paths::config_file().string());
    }
    config_on_disk_ = read_config_file();
    std::error_code stamped;
    config_stamp_ = std::filesystem::last_write_time(paths::config_file(), stamped);
    engine_->apply_config(config_);
    refresh_prices();
    // What the last check found was the newest of the other kind.
    if (config_.ui.prereleases != prereleases) {
        begin_update_check();
    }
}

void App::follow_config_file() {
    const auto now = std::chrono::steady_clock::now();
    // A fine-tune being tried has a seat that is in the engine and not the
    // file: picked up after it, rather than taken away in the middle.
    if (now - config_checked_ < std::chrono::seconds(1) || !testing_.empty()) {
        return;
    }
    config_checked_ = now;
    std::error_code ec;
    const auto stamp = std::filesystem::last_write_time(paths::config_file(), ec);
    if (ec || stamp == config_stamp_) {
        return;
    }
    config_stamp_ = stamp;
    const std::string saved = read_config_file();
    if (saved.empty() || saved == config_on_disk_) {
        return;
    }
    config_on_disk_ = saved;
    std::optional<Config> merged = merge_saved_config(config_, config_, saved);
    if (!merged) {
        return;
    }
    config_ = std::move(*merged);
    config_.resolve_models();
    state_.configure_seats(config_);
    engine_->apply_config(config_);
    refresh_prices();
}

void App::refresh_prices() {
    // Only where a provider is asked anything: nowhere else has a cost to put
    // a price on, and nothing else is a reason to reach for the list.
    if (config_.providers.empty()) {
        return;
    }
    workers_.post([] { prices::refresh(); });
}

std::vector<shelf::Entry> App::shelf_entries() const {
    return store_ ? store_->shelf() : std::vector<shelf::Entry>{};
}

std::string App::shelf_remove(const std::string& path) {
    if (!store_) {
        return "no conversation is open";
    }
    std::vector<shelf::Entry>& entries = store_->shelf();
    const auto kept = std::find_if(entries.begin(), entries.end(),
                                   [&path](const shelf::Entry& entry) { return entry.path == path; });
    if (kept == entries.end()) {
        return path + " is not on the shelf";
    }
    // Only ever a file under this conversation's folder, whatever the page sent.
    const std::filesystem::path file = shelf::inside(project_root(), path);
    std::error_code ec;
    if (!file.empty() && std::filesystem::is_regular_file(file, ec)) {
        std::filesystem::remove(file, ec);
        if (ec) {
            return "could not delete " + path + ": " + ec.message();
        }
    }
    entries.erase(kept);
    ++shelf_revision_;
    const Snapshot snapshot = state_.snapshot();
    std::string    error;
    store_->save(snapshot.turns, snapshot.session_usage, error);
    return error;
}

void App::gather_made() {
    if (!store_ || !made_from_) {
        return;
    }
    {
        const std::lock_guard<std::mutex> lock(gathering_->mutex);
        gathering_->since = *made_from_;
        if (gathering_->looking) {
            gathering_->again = true;   // the one under way may have passed it by
            return;
        }
        gathering_->looking = true;
    }
    workers_.post([this, gathering = gathering_, root = project_root(), since = *made_from_] {
        for (bool more = true; more;) {
            std::vector<std::string> made;
            try {
                made = shelf::made_since(root, since);
            } catch (...) {
                // A folder that changed under the walk. The next look has it.
            }
            const std::lock_guard<std::mutex> lock(gathering->mutex);
            gathering->found = std::move(made);
            more = std::exchange(gathering->again, false);
            gathering->looking = more;
        }
        wake();
    });
}

void App::shelve(const std::vector<std::string>& made) {
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
                         std::chrono::system_clock::now().time_since_epoch()).count();
    if (shelf::merge(store_->shelf(), made, now)) {
        ++shelf_revision_;
        unsaved_ = true;
    }
}

void App::shelve_found() {
    std::optional<std::vector<std::string>> made;
    {
        const std::lock_guard<std::mutex> lock(gathering_->mutex);
        made = std::exchange(gathering_->found, std::nullopt);
    }
    if (made && store_) {
        shelve(*made);
    }
}

void App::put_away_session() {
    persist_session();
    if (!store_) {
        return;
    }
    bool                            looking = false;
    std::filesystem::file_time_type since{};
    {
        const std::lock_guard<std::mutex> lock(gathering_->mutex);
        looking = gathering_->looking;
        since   = gathering_->since;
    }
    if (looking) {
        // A click straight after the prompt ended, so this is rare, and the
        // look is over sooner here than behind whatever the workers are at.
        shelve(shelf::made_since(project_root(), since));
    }
    gathering_ = std::make_shared<Gathering>();
    persist_session();
}

void App::persist_at_close() {
    running_kept_ = {};
    persist_session();
}

void App::persist_session() {
    // Nothing to write a history into. A conversation cannot have happened
    // without a project -- the composer is closed until one is open -- but this
    // is called from housekeeping and from open_project, so it says so rather
    // than trusting that.
    if (!store_) {
        return;
    }
    shelve_found();
    const Snapshot snapshot = state_.snapshot();
    const Turn*   running  = nullptr;
    std::size_t   finished = 0;
    std::uint64_t newest   = 0;
    for (const Turn& turn : snapshot.turns) {
        if (turn.streaming) {
            running = &turn;
        } else {
            ++finished;
            newest = std::max(newest, turn.revision);
        }
    }
    // The shelf. A prompt is looked at from when it began, as each of its
    // actions lands -- a file written, a command run -- and once more when
    // it ends, so a page or a PDF is on the shelf as soon as it is made.
    if (running != nullptr) {
        if (!made_from_) {
            // A moment of slack: a file system that keeps whole seconds would
            // otherwise put a file written at once before the prompt began.
            made_from_ = std::filesystem::file_time_type::clock::now() - std::chrono::seconds(2);
        }
        if (running->actions.size() > made_actions_) {
            made_actions_ = running->actions.size();
            gather_made();
        }
    } else if (made_from_) {
        gather_made();
        made_from_.reset();
        made_actions_ = 0;
    }
    bool changed = unsaved_ || finished != persisted_turns_ || newest != persisted_revision_;
    if (running == nullptr) {
        running_kept_ = {};
    } else if (running->revision != running_kept_.revision) {
        const bool acted = running->actions.size() != running_kept_.actions;
        changed = changed || std::chrono::steady_clock::now() - running_kept_.at
                                 >= (acted ? std::chrono::seconds(2) : std::chrono::seconds(10));
    }
    if (!changed) {
        return;
    }
    std::string error;
    if (!store_->save(snapshot.turns, snapshot.session_usage, error) && error != save_error_) {
        // Said once, not tried again at every push: the next turn is the next
        // try, and a full disk does not empty itself thirty times a second.
        say("Chat not saved: " + error);
        save_error_ = error;
    }
    persisted_turns_    = finished;
    persisted_revision_ = newest;
    unsaved_            = false;
    if (running != nullptr) {
        running_kept_ = {running->revision, running->actions.size(), std::chrono::steady_clock::now()};
    }
}

void App::absorb_written_examples() {
    const std::vector<std::pair<ExpertId, std::vector<std::string>>> written =
        engine_->take_written_examples();
    if (written.empty()) {
        return;
    }
    update_config([&written](Config& config) {
        for (const auto& [id, examples] : written) {
            if (const std::optional<std::size_t> seat = config.roster.find(id)) {
                Expert expert = config.roster.at(*seat);
                expert.examples = examples;
                config.roster.update(id, expert);
            }
        }
    });
    for (const auto& [id, examples] : written) {
        say(expert_label(config_.roster, id) + ": the delegator wrote "
            + std::to_string(examples.size()) + " example questions to route on");
    }
}

void App::absorb_starter_model() {
    // The model the first start fetched for a machine with none: seated, so
    // the first thing typed has somebody to answer it. See starter.hpp.
    const std::optional<std::string> file = setup_.take_model();
    if (!file) {
        return;
    }
    update_config([&file](Config& config) { starter::seat(config, *file); });
    state_.add_notice(*file + " is ready, as Programming: the expert prompts go to");
    wake();
}

std::string App::open_project(const std::filesystem::path& root) {
    std::error_code ec;
    if (!std::filesystem::is_directory(root, ec)) {
        return root.string() + " is not a directory";
    }
    if (engine_->is_busy()) {
        // A turn still being written is about the directory it started in.
        // Moving the ground under it would have it work somewhere it was not
        // asked to.
        return "finish or stop what is running before opening another project";
    }

    // Asked once per directory, and remembered. `--no-trust` is the way past
    // it for a scripted run, where there is nobody to answer a modal.
    if (!skip_trust_ && !trust_.is_trusted(root)) {
        pending_trust_ = root;
        return {};
    }

    const Project project = Project::at(root);
    put_away_session();

    store_ = std::make_unique<SessionStore>(project);
    engine_->set_project(project.root);
    engine_->reset_history();
    state_.clear_turns();
    state_.set_session_usage({});
    state_.clear_notices();
    state_.set_project_usage(store_->project_usage());
    persisted_turns_ = 0;

    // A scratch folder is a chat's, not a project anybody chose: it is in
    // the recent chats, and not among the projects.
    if (!is_scratch(project.root)) {
        remember_project(project.root);
    }
    // Nothing said in the transcript: the top bar shows the folder, and the
    // side menu which project it is.
    return {};
}

std::string App::open_scratchpad() {
    // A folder of its own for every new chat, named for when it began, so
    // what one conversation makes is not mixed into the next one's.
    const std::filesystem::path parent = paths::scratchpad_dir();
    const std::tm local = util::local_time(std::time(nullptr));
    char stamp[32];
    std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &local);
    std::filesystem::path root = parent / stamp;
    std::error_code ec;
    for (int n = 2; std::filesystem::exists(root, ec) && n < 100; ++n) {
        root = parent / (std::string(stamp) + "-" + std::to_string(n));
    }
    std::filesystem::create_directories(root, ec);
    if (ec) {
        return "could not make " + root.string() + ": " + ec.message();
    }
    util::hide_folder(paths::home_folder());
    // Crucible's own folder: there is nobody else's say to ask for. Trusting
    // the parent covers every scratch folder under it.
    if (!trust_.is_trusted(parent)) {
        trust_.trust(parent);
    }
    return open_project(root);
}

void App::close_project() {
    put_away_session();
    store_.reset();
    engine_->set_project({});
    engine_->reset_history();
    state_.clear_turns();
    state_.set_session_usage({});
    state_.set_pending_edit(nullptr);
    persisted_turns_ = 0;
    wake();
}

namespace {

/// What a conversation is named from: its first exchange that happened --
/// not one still arriving, stopped, or whose "reply" is the error that
/// stopped it. Empty while it has had none.
template <typename Turns>
std::string naming_excerpt(const Turns& turns) {
    const auto clip = [](const std::string& text, std::size_t most) {
        return text.size() > most ? text.substr(0, most) + "..." : text;
    };
    for (const Turn& turn : turns) {
        if (turn.streaming || turn.failed || turn.canceled || turn.reply.empty()) {
            continue;
        }
        return "Question: " + clip(turn.prompt, 500) + "\nAnswer: " + clip(turn.reply, 400);
    }
    return {};
}

/// Whether the delegator is in memory now: when a name costs no load.
bool delegator_in_memory(const AppState& state) {
    const std::vector<LocalModel> loaded = state.snapshot().local_models;
    return std::any_of(loaded.begin(), loaded.end(), [](const LocalModel& model) { return model.delegator; });
}

}  // namespace

void App::name_sessions() {
    // Names that have come back, filed where their conversation is: on the
    // one being recorded when it is still that one, in its file otherwise.
    for (Engine::SessionName& named : engine_->take_session_names()) {
        {
            // An old one answered, named or not: the next may be asked.
            const std::lock_guard<std::mutex> lock(old_naming_.mutex);
            if (!old_naming_.asked.empty() && old_naming_.asked == named.session) {
                old_naming_.asked.clear();
                old_naming_.at = std::chrono::steady_clock::now();
            }
        }
        if (named.name.empty()) {
            continue;   // none could be written; its first prompt stands in
        }
        if (store_ && store_->session_id() == named.session
            && Project::at(named.root).root == store_->project().root) {
            store_->set_name(named.name);
            std::string error;
            const Snapshot snapshot = state_.snapshot();
            store_->save(snapshot.turns, snapshot.session_usage, error);
        } else {
            std::string error;
            if (SessionStore(Project::at(named.root)).rename(named.session, named.name, error)) {
                ++names_filed_;
            }
        }
    }

    // And a name asked for the conversation on screen, once it has an
    // exchange worth naming and has been written down.
    if (!store_ || !store_->name().empty() || persisted_turns_ == 0) {
        return;
    }
    const std::string key = store_->project().root.string() + '\n' + store_->session_id();
    if (std::find(naming_asked_.begin(), naming_asked_.end(), key) != naming_asked_.end()) {
        return;
    }
    // One reopened from before names existed is named as the old ones are,
    // in passing: opening it asked for no model, and its first words are
    // what it is listed by already.
    const bool reopened = key == reopened_;
    if (reopened && (engine_->is_busy() || !delegator_in_memory(state_))) {
        return;
    }
    const std::string excerpt = naming_excerpt(state_.snapshot().turns);
    if (excerpt.empty()) {
        return;
    }
    naming_asked_.push_back(key);
    engine_->name_session(store_->session_id(), store_->project().root, excerpt, reopened);
}

void App::name_old_session() {
    // A breath between one and the next, so a prompt seldom waits behind
    // one; and an answer that never comes -- asked as the orchestrator went
    // away -- is not waited on for good.
    constexpr auto kPace   = std::chrono::seconds(15);
    constexpr auto kGiveUp = std::chrono::minutes(2);
    const auto now = std::chrono::steady_clock::now();
    {
        const std::lock_guard<std::mutex> lock(old_naming_.mutex);
        if (old_naming_.none_left || old_naming_.looking
            || now - old_naming_.at < (old_naming_.asked.empty() ? kPace : kGiveUp)) {
            return;
        }
    }
    // Between prompts, with the delegator in memory already.
    if (engine_->is_busy() || !delegator_in_memory(state_)) {
        return;
    }
    {
        const std::lock_guard<std::mutex> lock(old_naming_.mutex);
        old_naming_.looking = true;
        old_naming_.asked.clear();
        old_naming_.at = now;
    }
    // The one on screen is name_sessions' to name.
    const std::string here =
        store_ ? store_->project().root.string() + '\n' + store_->session_id() : std::string();
    // On a worker: the list is read from every project's history.
    workers_.post([this, here] {
        bool asked = false;
        // The 24 the side menu lists: the first with no name, an
        // exchange to name it from, and no answer yet this run.
        for (const SessionSummary& chat : recent_chats(24)) {
            const Project project = Project::at(chat.project);
            const std::string key = project.root.string() + '\n' + chat.id;
            if (!chat.name.empty() || key == here) {
                continue;
            }
            {
                const std::lock_guard<std::mutex> lock(old_naming_.mutex);
                if (std::find(old_naming_.tried.begin(), old_naming_.tried.end(), key)
                    != old_naming_.tried.end()) {
                    continue;
                }
                old_naming_.tried.push_back(key);
            }
            std::vector<Turn> turns;
            TokenUsage        usage;
            std::string       error;
            if (!SessionStore(project).load(chat.id, turns, usage, error)) {
                continue;
            }
            const std::string excerpt = naming_excerpt(turns);
            if (excerpt.empty()) {
                continue;
            }
            {
                // Said before it is asked, so an answer quicker than this
                // thread is still known for whose it is.
                const std::lock_guard<std::mutex> lock(old_naming_.mutex);
                old_naming_.asked = chat.id;
            }
            engine_->name_session(chat.id, project.root, excerpt, /*spare=*/true);
            asked = true;
            break;
        }
        const std::lock_guard<std::mutex> lock(old_naming_.mutex);
        old_naming_.looking   = false;
        old_naming_.none_left = !asked;
        old_naming_.at        = std::chrono::steady_clock::now();
    });
}

std::string App::session_id() const {
    return store_ ? store_->session_id() : std::string();
}

std::string App::session_name() const {
    return store_ ? store_->name() : std::string();
}

std::string App::new_session() {
    if (engine_->is_busy()) {
        return "finish what is running before starting a new conversation";
    }
    // A new chat belongs to no project: the one on screen is put away, and
    // the first message of the next opens a scratch folder for it. A new
    // conversation in a project is had by opening the project.
    close_project();
    return {};
}

std::string App::clear_trust() {
    return trust_.clear() ? std::string() : "could not write " + paths::trust_file().string();
}

void App::answer_trust(bool trusted) {
    if (!pending_trust_) {
        return;
    }
    const std::filesystem::path root = *pending_trust_;
    pending_trust_.reset();
    if (!trusted) {
        if (!project_open()) {
            say("not trusted: choose a folder to work in");
        }
        return;
    }
    trust_.trust(root);
    if (const std::string error = open_project(root); !error.empty()) {
        say(error);
    }
}

// ---------------------------------------------------------------------------
// Actions
// ---------------------------------------------------------------------------

bool App::retry_turn(std::size_t index, std::optional<ExpertId> expert) {
    if (engine_->is_busy()) {
        return false;   // the buttons are not offered then; this is the belt to that brace
    }
    // Asked again is a turn like any other, and none is answered while a
    // benchmark has the cards. Before the transcript is cut, not after.
    if (engine_->benching()) {
        return false;
    }
    const Snapshot snapshot = state_.snapshot();
    if (index >= snapshot.turns.size()) {
        return false;
    }
    const std::string prompt = snapshot.turns[index].prompt;
    std::vector<attach::Attachment> attachments;
    for (const TurnAttachment& tile : snapshot.turns[index].attachments) {
        attachments.push_back(attach::from_tile(tile));
    }
    state_.truncate_turns(index);
    rebuild_history();
    engine_->submit(prompt, std::move(expert), std::move(attachments));
    return true;
}

bool App::delete_turn(std::size_t index) {
    if (engine_->is_busy()) {
        return false;
    }
    state_.remove_turn(index);
    rebuild_history();
    persist_session();
    return true;
}

void App::rebuild_history() {
    engine_->restore_history(history_of(state_.snapshot().turns));

    // The session file is written from the turn count, so a shorter transcript
    // has to reset it or the next save believes it has already stored turns
    // that are no longer there.
    persisted_turns_ = 0;
}

std::string App::open_session(const std::string& id) {
    if (!store_) {
        return "no project is open, and conversations are kept per project";
    }
    if (engine_->is_busy()) {
        return "finish what is running before opening another conversation";
    }

    std::vector<Turn> turns;
    TokenUsage        usage;
    std::string       error;
    if (!store_->load(id, turns, usage, error)) {
        return error.empty() ? "could not read that conversation" : error;
    }

    // What is on screen and what the expert can see are set together. Putting
    // the turns back without the history would give an expert a transcript it
    // has no memory of, and it would answer the next question as though the
    // conversation had not happened.
    put_away_session();
    state_.clear_turns();
    state_.set_session_usage(usage);
    for (Turn& turn : turns) {
        state_.restore_turn(std::move(turn));
    }
    store_->adopt(id);
    rebuild_history();
    // As it is on disk already: nothing to save until something changes.
    const Snapshot restored = state_.snapshot();
    persisted_turns_    = restored.turns.size();
    persisted_revision_ = 0;
    for (const Turn& turn : restored.turns) {
        persisted_revision_ = std::max(persisted_revision_, turn.revision);
    }
    reopened_ = store_->project().root.string() + '\n' + id;
    return {};
}

std::string App::delete_session(const std::string& id, const std::filesystem::path& root) {
    if (engine_->is_busy()) {
        return "finish what is running first";
    }
    const Project project = Project::at(root);
    // The one on screen is put away first, as New chat does: left open, it
    // would be written straight back by the next save.
    if (store_ && store_->project().root == project.root && store_->session_id() == id) {
        close_project();
    }
    std::string error;
    if (!SessionStore(project).remove(id, error)) {
        return error;
    }
    // A chat's scratch folder is that chat's, and is what it made: with its
    // last conversation gone, it goes too, and its history with it. Never
    // the Scratchpad itself, and never a project somebody opened.
    std::error_code ec;
    const std::filesystem::path scratchpad =
        std::filesystem::weakly_canonical(paths::scratchpad_dir(), ec);
    if (is_scratch(project.root) && project.root.parent_path() == scratchpad
        && SessionStore(project).list(1).empty()) {
        if (store_ && store_->project().root == project.root) {
            close_project();
        }
        // On a worker: what a chat made can be a node_modules, and the
        // window is not frozen while it goes.
        workers_.post([root = project.root, dir = project.dir] {
            std::error_code gone;
            std::filesystem::remove_all(root, gone);
            std::filesystem::remove_all(dir, gone);
        });
    }
    return {};
}

// ---------------------------------------------------------------------------
// Trying a fine-tune before keeping it
// ---------------------------------------------------------------------------

namespace {

/// The recipe with that id, from what is on disk.
std::optional<lab::Recipe> recipe_by_id(const std::string& id) {
    for (const lab::Recipe& saved : lab::saved_recipes()) {
        if (saved.id == id) {
            return saved;
        }
    }
    return std::nullopt;
}

}  // namespace

std::string App::test_begin(const std::string& recipe_id) {
    const std::optional<lab::Recipe> recipe = recipe_by_id(recipe_id);
    if (!recipe) {
        return "no such expert";
    }
    if (recipe->trained_path.empty()) {
        return "that one has not produced a file yet";
    }
    std::error_code ec;
    if (!std::filesystem::exists(recipe->trained_path, ec)) {
        return "the trained file is not where the recipe says it is:\n"
               + recipe->trained_path;
    }
    if (engine_->is_busy()) {
        return "finish what is running first";
    }

    Config edited = config_;
    Expert expert;
    expert.id    = kTestSeat;
    expert.name  = recipe->name + " (testing)";
    expert.blurb = recipe->purpose.empty()
                       ? std::string("A fine-tune being tried before it is kept.")
                       : recipe->purpose;

    std::string error;
    if (!edited.roster.add(std::move(expert), error)) {
        return error;
    }
    ModelParams params = edited.defaults;
    params.model       = recipe->trained_path;
    edited.experts[ExpertId(kTestSeat)] = params;

    // To the engine and nowhere else. update_config would write this to the
    // config file, and the seat is meant to last exactly as long as the
    // window that asked for it.
    engine_->apply_config(edited);
    testing_ = recipe_id;
    return {};
}

void App::test_end() {
    if (testing_.empty()) {
        return;
    }
    testing_.clear();
    // The real configuration back, which is the one that was never changed.
    engine_->apply_config(config_);
}

std::string App::keep(const std::string& recipe_id) {
    std::optional<lab::Recipe> recipe = recipe_by_id(recipe_id);
    if (!recipe) {
        return "no such expert";
    }
    test_end();

    // A seat, which is what keeping it is for -- first, and the recipe marked
    // finished only once there is one: the other way round, a roster that
    // refused the seat left a recipe saying "On the roster" with no seat
    // behind it. Skipped where the roster already has one by that name:
    // keeping the same expert twice should not produce two of it.
    std::string error;
    bool        seated = false;
    if (!config_.roster.find(recipe->name)) {
        // What it is for, which routing reads; the wizard does not insist on
        // one, and the roster refuses a seat without. Seated the way New
        // expert seats one, by the same code.
        const std::string blurb = recipe->purpose.empty() ? recipe->name : recipe->purpose;
        if (std::string refused = api::add_expert(*this, recipe->name, blurb, recipe->trained_path);
            !refused.empty()) {
            return refused;
        }
        seated = true;
    }

    recipe->stage       = lab::Stage::Finished;
    recipe->finished_at = lab::now_seconds();
    if (!lab::save(*recipe, error)) {
        return error;
    }
    say(recipe->name + (seated ? " is finished and has joined the experts" : " is finished"));
    return {};
}

void App::begin_update_check() {
    // The cache first, and always: it is a file read, it is what the last check
    // found, and it is what the window shows until a new answer arrives. Read
    // as nothing when it was found with the Pre-releases box the other way.
    update::State cached;
    update::read_cache(cached);
    update_ = update::for_channel(std::move(cached), config_.ui.prereleases);

    if (!config_.ui.check_updates || update_checking_ != nullptr) {
        return;
    }
    // On a thread, like every other errand that leaves the machine. A version
    // check that made the window wait for a network round trip at startup would
    // be a worse bug than the one it is trying to tell you about.
    auto check = std::make_shared<UpdateCheck>();
    update_checking_ = check;
    // In the pool rather than on a thread of its own left to finish whenever:
    // the pool is joined before this object goes away, and a detached thread
    // that woke up afterwards would be calling into one that had.
    // The box read here, not on the worker: the configuration is this thread's.
    workers_.post([this, check, prereleases = config_.ui.prereleases]() {
        update::State state = update::refresh(prereleases);
        {
            const std::lock_guard<std::mutex> lock(check->mutex);
            check->state = std::move(state);
            check->done  = true;
        }
        wake();
    });
}

void App::collect_update_check() {
    // A copy, so the check outlives the lock taken on its mutex: the worker's
    // copy is gone by the time the answer is here, and resetting the only
    // other one inside the lock unlocked a mutex that had been freed.
    const std::shared_ptr<UpdateCheck> check = update_checking_;
    if (check == nullptr) {
        return;
    }
    update::State found;
    {
        const std::lock_guard<std::mutex> lock(check->mutex);
        if (!check->done) {
            return;
        }
        found = check->state;
    }
    update_checking_.reset();
    // Asked before the box changed: the newest of the other kind, so asked
    // again for this one.
    if (found.prereleases != config_.ui.prereleases) {
        begin_update_check();
        return;
    }
    update_ = std::move(found);

    // Said once, when the answer comes back. The gear carries a dot from then
    // on, and this is the line that says what the dot means.
    if (update_available()) {
        say("Crucible " + update_.latest + " is available. To update: "
            + update::update_command(update_.latest));
    }
}

}  // namespace crucible::gui
