// SPDX-License-Identifier: MIT
//
// The one piece of memory the engine thread and the UI thread share.
//
// The locking rule is simple and worth keeping that way: every public method
// takes the mutex for its whole body, and nothing calls out to unknown code
// while holding it. Filesystem work is done before the lock is taken, so the
// render thread is never blocked behind a stat() call.
#include "crucible/engine/state.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>

#include "crucible/util/text.hpp"

namespace crucible {
namespace {

/// Now, in milliseconds since the epoch: what the page measures a time
/// against, on the same machine's clock.
std::int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

/// The most of a file being written or of a command's output an activity
/// carries. See Activity::kTail.
constexpr std::size_t kActivityTail = Activity::kTail;

/// The last `most` bytes of `text`, from the start of a line where there is
/// one in reach and never through a character.
std::string last_of(std::string_view text, std::size_t most) {
    if (text.size() <= most) {
        return std::string(text);
    }
    std::size_t from = text.size() - most;
    const std::size_t line = text.find('\n', from);
    if (line != std::string_view::npos && line + 1 < text.size() && line - from < most / 4) {
        from = line + 1;
    }
    while (from < text.size() && (static_cast<unsigned char>(text[from]) & 0xC0U) == 0x80U) {
        ++from;
    }
    return std::string(text.substr(from));
}

/// What of `text` an activity keeps, its last kActivityTail bytes in whole
/// UTF-8. Cut to twice that before it is scrubbed, which leaves the second
/// cut a line to start at, so that the cost is the tail's and not the text's.
std::string kept_tail(std::string_view text) {
    return last_of(detail::scrub_utf8(last_of(text, 2 * kActivityTail)), kActivityTail);
}

}  // namespace

std::string_view mood_label(Mood mood) {
    switch (mood) {
        case Mood::Idle:     return "idle";
        case Mood::Routing:  return "routing";
        case Mood::Loading:  return "loading";
        case Mood::Thinking: return "thinking";
        case Mood::Talking:  return "answering";
        case Mood::Error:    return "error";
    }
    return "idle";
}

std::vector<Turn> TurnList::copy() const {
    std::vector<Turn> out;
    out.reserve(turns_.size());
    for (const Shared& turn : turns_) {
        out.push_back(*turn);
    }
    return out;
}

Snapshot AppState::snapshot() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    Snapshot copy;
    copy.mood     = mood_;
    copy.status   = status_;
    copy.status_since = status_since_;
    copy.activity = activity_;
    copy.roster   = roster_;
    copy.bench    = bench_;
    copy.pending_edit = pending_edit_;
    copy.context_used = context_used_;
    copy.context_size = context_size_;
    copy.seats    = seats_;
    copy.resident        = resident_;
    copy.local_models    = local_models_;
    copy.linked          = linked_;
    copy.delegator_ready = delegator_ready_;
    copy.delegator_progress = delegator_progress_;
    copy.delegator_unmeasured = delegator_unmeasured_;
    copy.delegator_problem  = delegator_problem_;
    // Pointers, not turns: a turn the frame holds is copied by whoever
    // writes to it next, so sharing it here costs a reference count.
    std::vector<TurnList::Shared> turns(turns_.begin(), turns_.end());
    copy.turns    = TurnList(std::move(turns));
    copy.notices  = notices_;
    copy.busy     = busy_;
    copy.session_usage = session_usage_;
    copy.project_usage = project_usage_;
    copy.live_tokens_per_second = live_rate_;
    return copy;
}

void AppState::set_mood(Mood mood, std::string status) {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (mood != mood_ || status != status_ || status_since_ == 0) {
        status_since_ = now_ms();
    }
    mood_   = mood;
    status_ = std::move(status);
}

std::optional<std::size_t> AppState::seat_index(const ExpertId& id) const {
    return roster_ ? roster_->find(id) : std::nullopt;
}

void AppState::set_seat(const ExpertId& id, SeatPhase phase, float progress) {
    const std::lock_guard<std::mutex> lock(mutex_);
    const std::optional<std::size_t> index = seat_index(id);
    // An id that is not on the roster is silently ignored rather than clamped
    // to a seat that does exist. It means a seat was ejected while work was in
    // flight, and lighting up whoever is at that index now would be a lie.
    if (!index || *index >= seats_.size()) {
        return;
    }
    seats_[*index].phase    = phase;
    seats_[*index].progress = progress;
}

void AppState::set_seat_progress(const ExpertId& id, float progress) {
    const std::lock_guard<std::mutex> lock(mutex_);
    const std::optional<std::size_t> index = seat_index(id);
    if (!index || *index >= seats_.size()) {
        return;
    }
    seats_[*index].progress = progress;
}

void AppState::configure_seats(const Config& config) {
    // Resolve existence outside the lock: stat-ing a dozen files while holding
    // the mutex would block the render thread for no reason.
    auto roster = std::make_shared<const Roster>(config.roster);
    std::vector<SeatState> seats(roster->size());
    for (std::size_t i = 0; i < roster->size(); ++i) {
        const ModelParams& params = config.expert(roster->at(i).id);
        if (params.model.empty()) {
            seats[i].phase = SeatPhase::Unconfigured;
        } else if (params.remote()) {
            // Nothing on disk to look for. What can be missing is the provider
            // the seat names, and that is the same kind of problem as a file
            // that is not there: assigned, and not going to answer.
            const Provider* provider = config.provider(params.provider);
            seats[i].phase    = provider != nullptr ? SeatPhase::Dormant : SeatPhase::Missing;
            seats[i].provider = provider != nullptr ? provider->label() : params.provider;
        } else if (std::filesystem::exists(params.path)) {
            seats[i].phase = SeatPhase::Dormant;
        } else {
            // Assigned but absent. Saying so is better than showing a seat as
            // ready and only failing when someone routes a prompt to it.
            seats[i].phase = SeatPhase::Missing;
        }
    }

    const std::lock_guard<std::mutex> lock(mutex_);
    // A seat mid-load is still loading, and one in memory is still there,
    // whatever setting was changed. Starting them over took the percentage
    // off a load in progress, and it did not come back.
    for (std::size_t i = 0; i < roster->size(); ++i) {
        if (seats[i].phase != SeatPhase::Dormant) {
            continue;
        }
        if (const std::optional<std::size_t> was = seat_index(roster->at(i).id); was && *was < seats_.size()) {
            const SeatState& old = seats_[*was];
            if (old.phase == SeatPhase::Loading || old.phase == SeatPhase::Active) {
                seats[i].phase    = old.phase;
                seats[i].progress = old.progress;
            }
        }
    }
    roster_ = std::move(roster);
    seats_  = std::move(seats);

    // A seat that was lit may not exist any more. Dropping the reference is
    // what stops the side menu drawing a connector to a row that is no longer
    // there after an Eject.
    if (resident_ && !seat_index(*resident_)) {
        resident_.reset();
    }
    if (linked_ && !seat_index(*linked_)) {
        linked_.reset();
    }
}

void AppState::set_resident(std::optional<ExpertId> id) {
    const std::lock_guard<std::mutex> lock(mutex_);
    // Demote whoever was previously lit. Several experts can be in memory at
    // once (see Snapshot::local_models), but only the one most recently asked
    // for is lit.
    for (SeatState& seat : seats_) {
        if (seat.phase == SeatPhase::Active) {
            seat.phase = SeatPhase::Dormant;
        }
    }
    resident_ = std::move(id);
    if (resident_) {
        if (const std::optional<std::size_t> index = seat_index(*resident_);
            index && *index < seats_.size()) {
            seats_[*index].phase    = SeatPhase::Active;
            seats_[*index].progress = 1.0F;
        }
    }
}

void AppState::set_local_models(std::vector<LocalModel> models) {
    const std::lock_guard<std::mutex> lock(mutex_);
    local_models_ = std::move(models);
}

void AppState::set_linked(std::optional<ExpertId> id) {
    const std::lock_guard<std::mutex> lock(mutex_);
    linked_ = std::move(id);
    // A seat is lit while work is flowing to it and dark the moment it stops.
    // Whether the weights are still in memory afterwards is a separate fact,
    // and one the status line already reports.
    for (SeatState& seat : seats_) {
        if (seat.phase == SeatPhase::Active) {
            seat.phase = SeatPhase::Dormant;
        }
    }
    if (linked_) {
        if (const std::optional<std::size_t> index = seat_index(*linked_);
            index && *index < seats_.size() && seats_[*index].phase == SeatPhase::Dormant) {
            seats_[*index].phase = SeatPhase::Active;
        }
    }
}

void AppState::set_bench(std::shared_ptr<const nlohmann::json> bench) {
    const std::lock_guard<std::mutex> lock(mutex_);
    bench_ = std::move(bench);
}

void AppState::set_delegator_ready(bool ready) {
    const std::lock_guard<std::mutex> lock(mutex_);
    delegator_ready_      = ready;
    delegator_progress_   = -1.0F;
    delegator_unmeasured_ = false;
}

void AppState::set_delegator_problem(std::string problem) {
    const std::lock_guard<std::mutex> lock(mutex_);
    delegator_problem_ = std::move(problem);
}

void AppState::set_delegator_progress(float progress) {
    const std::lock_guard<std::mutex> lock(mutex_);
    delegator_progress_   = progress < 0.0F ? 0.0F : (progress > 1.0F ? 1.0F : progress);
    delegator_unmeasured_ = false;
}

void AppState::set_delegator_loading() {
    const std::lock_guard<std::mutex> lock(mutex_);
    delegator_progress_   = -1.0F;
    delegator_unmeasured_ = true;
}

Turn& AppState::writable(std::size_t index) {
    std::shared_ptr<Turn>& slot = turns_[index];
    // Somebody besides this state holds it: a frame being drawn, or one a
    // thread has yet to let go of. Theirs stays as it was; this one is new.
    // A count read as more than one while a frame lets go only costs a copy.
    if (slot.use_count() > 1) {
        slot = std::make_shared<Turn>(*slot);
    } else {
        // The count is read without ordering. A frame let go of its copy
        // with a release, and this fence is what puts its last reads of the
        // turn before the write that follows; without it the two race, as
        // ThreadSanitizer found with a reply read beside a token appended.
        std::atomic_thread_fence(std::memory_order_acquire);
    }
    slot->revision = ++turn_clock_;
    return *slot;
}

std::size_t AppState::push_turn(Turn turn) {
    turn.revision = ++turn_clock_;
    turn.base     = turn.revision;
    turns_.push_back(std::make_shared<Turn>(std::move(turn)));
    return turns_.size() - 1;
}

std::size_t AppState::begin_turn(std::string prompt, std::vector<TurnAttachment> attachments) {
    const std::lock_guard<std::mutex> lock(mutex_);
    Turn turn;
    turn.prompt      = std::move(prompt);
    turn.attachments = std::move(attachments);
    turn.streaming = true;
    return push_turn(std::move(turn));
}

bool AppState::acted(std::size_t turn) const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return turn < turns_.size() && !turns_[turn]->actions.empty();
}

void AppState::restore_turn(Turn turn) {
    const std::lock_guard<std::mutex> lock(mutex_);
    turn.streaming = false;
    push_turn(std::move(turn));
}

void AppState::set_route(std::size_t turn, RouteDecision route) {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (turn < turns_.size()) {
        writable(turn).route = std::move(route);
    }
}

void AppState::append_reply(std::size_t turn, std::string_view chunk) {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (turn < turns_.size()) {
        writable(turn).reply.append(chunk);
    }
}

void AppState::append_reasoning(std::size_t turn, std::string_view chunk) {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (turn < turns_.size()) {
        writable(turn).reasoning.append(chunk);
    }
}

void AppState::set_reply(std::size_t turn, std::string text) {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (turn < turns_.size()) {
        // Written over rather than added to: the page is sent it whole.
        Turn& entry = writable(turn);
        entry.reply = std::move(text);
        entry.base  = entry.revision;
    }
}

void AppState::add_action(std::size_t turn, TurnAction action) {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (turn < turns_.size()) {
        Turn& entry       = writable(turn);
        action.thought_at = entry.reasoning.size();
        entry.actions.push_back(std::move(action));
    }
}

void AppState::finish_turn(std::size_t turn, const GenerationStats& stats, long load_ms) {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (turn >= turns_.size()) {
        return;
    }
    Turn& entry = writable(turn);
    entry.streaming         = false;
    entry.canceled         = stats.canceled;
    entry.tokens_per_second = stats.tokens_per_second();
    entry.prompt_tokens     = stats.prompt_tokens;
    entry.output_tokens     = stats.output_tokens;
    entry.load_ms           = load_ms;

    // The session total counts every generation, canceled ones included --
    // the tokens were produced either way, and hiding them would make the
    // readout disagree with what the machine actually did.
    session_usage_.add(stats);
    project_usage_.add(stats);
    live_rate_ = 0.0;
}

void AppState::set_live_rate(double tokens_per_second) {
    const std::lock_guard<std::mutex> lock(mutex_);
    live_rate_ = tokens_per_second;
}

void AppState::set_activity(Activity activity) {
    // Before the lock, and the tail alone. A file being written through a
    // call came whole, a few times a second, and scrubbing all of it under
    // the lock held up every frame and every token behind it for as long as
    // the file was long.
    activity.tail = kept_tail(activity.tail);
    const std::lock_guard<std::mutex> lock(mutex_);
    if (activity.since == 0) {
        activity.since = activity_ && activity_->kind == activity.kind && activity_->detail == activity.detail
                             ? activity_->since
                             : now_ms();
    }
    activity_ = std::move(activity);
}

void AppState::activity_output(std::string_view chunk) {
    // Counted and scrubbed before the lock too, as set_activity's is.
    const auto        lines = static_cast<std::uint32_t>(std::count(chunk.begin(), chunk.end(), '\n'));
    const std::string clean = kept_tail(chunk);
    const std::lock_guard<std::mutex> lock(mutex_);
    if (!activity_) {
        return;
    }
    activity_->bytes += chunk.size();
    activity_->lines += lines;
    // A chunk longer than the tail is all of it, cut where a line starts.
    activity_->tail = chunk.size() > kActivityTail ? clean : last_of(activity_->tail + clean, kActivityTail);
}

void AppState::activity_progress(float progress) {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (activity_) {
        activity_->progress = progress;
    }
}

void AppState::clear_activity() {
    const std::lock_guard<std::mutex> lock(mutex_);
    activity_.reset();
}

void AppState::set_project_usage(TokenUsage usage) {
    const std::lock_guard<std::mutex> lock(mutex_);
    project_usage_ = usage;
}

void AppState::fail_turn(std::size_t turn, std::string_view reason, long load_ms) {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (turn >= turns_.size()) {
        return;
    }
    Turn& entry = writable(turn);
    entry.streaming = false;
    entry.failed    = true;
    entry.load_ms   = load_ms;
    live_rate_      = 0.0;
    if (entry.reply.empty()) {
        entry.reply = reason;
    }
}

void AppState::remove_turn(std::size_t turn) {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (turn >= turns_.size()) {
        return;
    }
    turns_.erase(turns_.begin() + static_cast<long>(turn));
}

void AppState::truncate_turns(std::size_t from) {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (from >= turns_.size()) {
        return;
    }
    turns_.erase(turns_.begin() + static_cast<long>(from), turns_.end());
}

void AppState::set_pending_edit(std::shared_ptr<const PendingEdit> edit) {
    const std::lock_guard<std::mutex> lock(mutex_);
    pending_edit_ = std::move(edit);
}

void AppState::set_context_used(int used, int size) {
    const std::lock_guard<std::mutex> lock(mutex_);
    context_used_ = used;
    context_size_ = size;
}

void AppState::cancel_turn(std::size_t turn, long load_ms) {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (turn >= turns_.size()) {
        return;
    }
    Turn& entry = writable(turn);
    entry.streaming = false;
    entry.canceled  = true;
    entry.load_ms   = load_ms;
    live_rate_      = 0.0;
}

void AppState::add_notice(std::string notice) {
    const std::lock_guard<std::mutex> lock(mutex_);
    // Shown in the side menu's status line, not in the chat: the transcript is
    // the conversation and nothing else. The newest is what the line says,
    // until the next change of mood says something else. Kept, bounded, for
    // the line's hover text -- the oldest go first.
    constexpr std::size_t kKept = 24;
    status_ = notice;
    notices_.push_back(std::move(notice));
    if (notices_.size() > kKept) {
        notices_.erase(notices_.begin(),
                       notices_.begin() + static_cast<long>(notices_.size() - kKept));
    }
}

void AppState::clear_notices() {
    const std::lock_guard<std::mutex> lock(mutex_);
    // What the newest of them put on the status line goes with them, unless
    // something has been said since: "not trusted: choose a folder to work
    // in" stayed there after a folder was chosen and opened.
    if (!notices_.empty() && status_ == notices_.back()) {
        status_.clear();
    }
    notices_.clear();
}

void AppState::clear_turns() {
    const std::lock_guard<std::mutex> lock(mutex_);
    turns_.clear();
}

void AppState::set_session_usage(TokenUsage usage) {
    const std::lock_guard<std::mutex> lock(mutex_);
    session_usage_ = usage;
    // How full the context is goes with it: the figure was the last
    // conversation's, and this one has had no turn yet to measure.
    context_used_ = 0;
    context_size_ = 0;
}

void AppState::set_busy(bool busy) {
    const std::lock_guard<std::mutex> lock(mutex_);
    busy_ = busy;
    // Whatever the turn was doing is over with it.
    if (!busy) {
        activity_.reset();
    }
}

bool AppState::busy() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return busy_;
}

}  // namespace crucible
