// SPDX-License-Identifier: MIT
// The one piece of memory the engine thread and the UI thread share.
//
// The engine never touches the interface and the interface never touches
// llama.cpp. They meet only here: the engine mutates this state under a lock
// and pokes whatever is drawing, which takes a Snapshot under the same lock.
// Nothing else crosses -- and because nothing does, the thing drawing can be
// a webview on one machine and a Python process on another.
#pragma once

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json_fwd.hpp>

#include "crucible/config/config.hpp"
#include "crucible/llm/model_host.hpp"
#include "crucible/routing/router.hpp"
#include "crucible/routing/expert.hpp"
#include "crucible/session/usage.hpp"
#include "crucible/tools/attachments.hpp"

namespace crucible {

/// What Crucible himself is doing, which is what the sprite animates.
enum class Mood {
    Idle,
    Routing,   ///< the delegator is reading the prompt
    Loading,   ///< an expert is being swapped in
    Thinking,  ///< the expert is ingesting the prompt, no output yet
    Talking,   ///< tokens are streaming
    Error,
};

std::string_view mood_label(Mood mood);

/// One expert, as drawn.
enum class SeatPhase {
    Unconfigured,  ///< no GGUF assigned to this subject; drawn hollow
    Missing,       ///< a model is assigned but the file is not there
    Dormant,       ///< assigned, present on disk, not in memory
    Loading,       ///< being read in right now
    Active,        ///< resident and answering
};

struct SeatState {
    SeatPhase phase    = SeatPhase::Unconfigured;
    float     progress = 0.0F;  ///< 0..1 while Loading

    /// The provider that answers for this seat, by the name it goes by on
    /// screen. Empty for a model on this machine, which is nearly all of them.
    ///
    /// Carried here so the panel can mark the seat: a prompt routed to it
    /// leaves the machine, and that should be visible before the prompt is
    /// sent rather than discoverable afterwards.
    std::string provider;
};

/// Something sent with a prompt: a file, a picture, a folder. See
/// attach::Tile.
using TurnAttachment = attach::Tile;

/// Something a turn did to the world, and what came back.
struct TurnAction {
    /// One line, as it reads in the transcript: "wrote src/calc.py  +12 -3".
    std::string summary;

    /// What it produced and is worth keeping: the diff of a write, the output
    /// of a command. Empty for the ones that produce nothing worth a block --
    /// a listing, a search that only wants its own summary line.
    std::string body;

    /// What `body` should be colored as: a file name for a write, a fence
    /// language otherwise. Empty lets the renderer work it out from the text.
    std::string language;

    /// A picture the action produced, by path: a screenshot it took, a
    /// picture it looked at. The window asks for the bytes when it draws it.
    std::string picture = {};

    /// How much of the turn's reasoning had been written when this happened,
    /// so the thinking can be read in among the work it led to. npos for an
    /// action saved before this was kept.
    std::size_t thought_at = std::string::npos;
};

/// One exchange. Kept as a unit so the transcript can show which expert
/// answered each turn, which is most of the point of the panel.
struct Turn {
    std::string            prompt;
    std::string            reply;

    /// What was attached to the prompt, in the order it was attached.
    std::vector<TurnAttachment> attachments;

    /// The working a reasoning model does on the way to `reply`.
    ///
    /// Kept apart from the reply for two reasons. It is not the answer, and
    /// showing it as one is what made gpt-oss look broken. And it must not go
    /// back into the model's context next turn -- the format's own guidance is
    /// that previous reasoning is dropped, and feeding it back teaches the
    /// model that thinking aloud is part of the transcript.
    std::string            reasoning;

    /// What this turn did besides talk: a page it looked up, a file it rewrote,
    /// a command it ran -- and what that produced.
    ///
    /// Shown above the reply, because these are the parts of a turn that left
    /// the machine or changed something on it, and a reader has to be able to
    /// see them whether or not the answer mentions them. A model that edits a
    /// file and then writes a summary of having edited a different one is not
    /// rare, and this is the record that catches it.
    ///
    /// `body` is the reason this is a struct rather than a line of text. The
    /// diff a write produced and the output a command printed used to be
    /// thrown away the moment the next round started -- the tool call was wiped
    /// off the transcript as "a request, not an answer" and everything it made
    /// went with it. Scrolling back through an hour of work found the summaries
    /// and none of the code. It is kept now, for the life of the turn.
    std::vector<TurnAction> actions;
    std::optional<RouteDecision> route;
    bool                   streaming = false;
    bool                   canceled = false;
    bool                   failed    = false;

    /// Crucible went away before this was finished: a crash, or a window
    /// closed over it. Read back from its session, where a turn is kept this
    /// way for as long as it runs; `canceled` is set with it. See
    /// SessionStore::save.
    bool                   interrupted = false;
    double                 tokens_per_second = 0.0;
    int                    prompt_tokens     = 0;
    int                    output_tokens     = 0;
    long                   load_ms           = 0;  ///< what this turn waited for models to load

    /// Which version of this turn this is: set from one counter every time
    /// any of it changes, so two copies with the same number are the same
    /// turn, word for word. What lets a frame send the page only the turns
    /// that moved (see api::PageTurns).
    std::uint64_t          revision = 0;

    /// The revision that everything this turn has said, thought and done
    /// since was added to the end of: the one it was begun at, or the one
    /// its reply was last written over at. A copy with the same base and a
    /// later revision is the same turn gone further, which is how a frame
    /// sends the page only what a reply still arriving adds (see
    /// api::PageTurns). Zero for a turn made by hand, which goes whole.
    std::uint64_t          base = 0;
};

/// The transcript as a frame holds it.
///
/// Each turn is shared with the state it was read from rather than copied.
/// A frame is taken up to thirty times a second, and copying every turn of a
/// long conversation into each one was most of what a long chat cost. A turn
/// a frame holds is never changed afterwards: the state copies the one it is
/// still writing first (AppState::writable), so a frame reads it without a
/// lock. Reads like a vector of turns: size, [], back, and a range-for over
/// `const Turn&`.
class TurnList {
public:
    using Shared = std::shared_ptr<const Turn>;

    class const_iterator {
    public:
        using iterator_category = std::forward_iterator_tag;
        using value_type        = Turn;
        using difference_type   = std::ptrdiff_t;
        using pointer           = const Turn*;
        using reference         = const Turn&;

        explicit const_iterator(std::vector<Shared>::const_iterator at) : at_(at) {}
        const Turn& operator*() const { return **at_; }
        const Turn* operator->() const { return at_->get(); }
        const_iterator& operator++() { ++at_; return *this; }
        const_iterator operator++(int) { const_iterator was = *this; ++at_; return was; }
        bool operator==(const const_iterator& other) const { return at_ == other.at_; }
        bool operator!=(const const_iterator& other) const { return at_ != other.at_; }

    private:
        std::vector<Shared>::const_iterator at_;
    };

    TurnList() = default;
    explicit TurnList(std::vector<Shared> turns) : turns_(std::move(turns)) {}

    std::size_t size() const { return turns_.size(); }
    bool empty() const { return turns_.empty(); }
    const Turn& operator[](std::size_t index) const { return *turns_[index]; }
    const Turn& back() const { return *turns_.back(); }
    const_iterator begin() const { return const_iterator(turns_.cbegin()); }
    const_iterator end() const { return const_iterator(turns_.cend()); }

    /// The turn as shared: the same pointer from frame to frame for as long
    /// as the turn does not change.
    const Shared& shared(std::size_t index) const { return turns_[index]; }

    /// Add a turn held whole, for whoever builds a frame by hand.
    void push_back(Turn turn) { turns_.push_back(std::make_shared<const Turn>(std::move(turn))); }

    /// Every turn as a copy, for code that wants its own.
    std::vector<Turn> copy() const;

private:
    std::vector<Shared> turns_;
};

/// A file edit an expert wants to make, waiting on an answer.
///
/// Present in a snapshot exactly while the engine is parked on it. The renderer
/// draws `before` and `after` side by side and the user picks one; the engine
/// is blocked on a condition variable the whole time, which is what makes this
/// a gate rather than a notification.
///
/// Both sides are carried whole rather than as a diff. A diff is the right way
/// to *review* a change and the wrong way to *choose* one: it shows what moved
/// and hides what the file becomes, and the question here is which of two files
/// you want on disk.
struct PendingEdit {
    std::string path;    ///< relative to the project root, as the expert named it
    std::string before;  ///< the file as it is; empty when the expert is creating it
    std::string after;   ///< the file as it would be
};

/// What a turn is doing this moment, when that is worth watching apart from a
/// reply arriving: the prompt being read, a file being written, a command
/// running, a search. Without it a turn writing a long file through a tool,
/// or running a script that makes a PDF, showed nothing at all for minutes:
/// the tool's arguments are not the reply, and a command's output came back
/// only once it was done. Drawn above the reply while it lasts.
struct Activity {
    /// route | read | think | write | run | search | check
    std::string kind;

    /// What it is doing, in a few words: "Reading the prompt", "Writing".
    std::string label;

    /// What it is doing it to: a file, a command, a query. May be empty.
    std::string detail;

    /// When it began, in milliseconds since the epoch, for the time beside it.
    std::int64_t since = 0;

    /// How far along, 0..1, where that is measured; negative where it is not.
    float progress = -1.0F;

    /// How much has been written so far, and in how many lines.
    std::uint64_t bytes = 0;
    std::uint32_t lines = 0;

    /// The last of what is being written or printed: a file's text as the
    /// model writes it, a command's output as it prints it. kTail bytes at
    /// most, and always whole UTF-8.
    std::string tail;

    /// The most of `tail` kept, in bytes, about the last forty lines. It is
    /// pushed to the page every frame it changes.
    static constexpr std::size_t kTail = 4096;

    /// What `tail` is colored as: a file name, or "shell" for output.
    std::string language;
};

/// A model in this machine's memory, as the right-hand panel lists it.
struct LocalModel {
    std::string   seat;              ///< the expert it was loaded for; empty for the delegator
    std::string   file;              ///< the model's file or folder name
    std::uint64_t bytes     = 0;     ///< what it holds in memory
    bool          delegator = false;
};

/// A consistent copy of everything the renderer needs for one frame.
struct Snapshot {
    Mood        mood = Mood::Idle;
    std::string status;

    /// When the mood or the status last changed, in milliseconds since the
    /// epoch: how long whatever the status line says has been going on.
    std::int64_t status_since = 0;

    /// What the turn is doing this moment, or nothing. See Activity.
    std::optional<Activity> activity;

    /// Who the seats are, for this frame.
    ///
    /// A shared pointer rather than a copy: the roster is a dozen structs of
    /// strings, and copying it into every frame at eleven frames a second to
    /// draw ten labels would be pure waste. It is immutable once published, so
    /// the renderer can read it without a lock, and adding an expert publishes a
    /// new one rather than editing this.
    std::shared_ptr<const Roster>       roster;

    /// Parallel to `roster->experts()`.
    std::vector<SeatState>              seats;
    std::optional<ExpertId>             resident;

    /// The expert this turn is flowing to, from the moment the delegator names
    /// it until the answer is finished. What the side menu draws the line to,
    /// and what makes a seat's dot light up -- residency is a different
    /// question, and the status line is where that is answered.
    std::optional<ExpertId>             linked;

    /// Is the delegator in memory and ready to route?
    ///
    /// Always true while it is set to stay loaded. With it set to load on
    /// demand this goes dark while an expert has the card and comes back when
    /// the delegator does, which is the honest picture of a machine that can
    /// only hold one of them at a time.
    bool delegator_ready = false;

    /// How far along the delegator's load is, 0..1, or negative when it is
    /// not loading. With the delegator set to load on demand this happens
    /// before every prompt, which makes it worth drawing.
    float delegator_progress = -1.0F;

    /// The delegator is loading and nothing says how far along it is, as an
    /// MLX model reads its weights without saying.
    bool delegator_unmeasured = false;

    /// Why the delegator could not be loaded, or empty when it was (or none is
    /// set). Drawn on the delegator's row in the side menu rather than in the
    /// chat: it is a fact about a seat, and prompts are routed on keywords
    /// until it changes.
    std::string delegator_problem;
    TurnList                            turns;
    std::vector<std::string>            notices;
    bool                                busy = false;

    /// How full the expert's context was on the last turn, and how big it is.
    ///
    /// Reported rather than estimated: it is what the expert's own tokenizer
    /// made of the conversation, through the expert's own chat template. Zero
    /// until a turn has run, because until then there is no model to ask.
    int context_used  = 0;
    int context_size  = 0;

    /// Every model in this machine's memory now: the delegator, the experts
    /// resident beside each other, an MLX model's server. Published when one
    /// loads or is let go, so a frame never waits on a load to find out.
    std::vector<LocalModel> local_models;

    /// Tokens the conversation on screen has spent. See
    /// AppState::set_session_usage.
    TokenUsage session_usage;

    /// Tokens this project has ever spent, loaded from disk at startup and
    /// kept in step as the session goes on.
    TokenUsage project_usage;

    /// The rate of the reply currently streaming, or 0 when nothing is. Shown
    /// in preference to the session average, because while an answer is
    /// arriving that is the number being asked about.
    double live_tokens_per_second = 0.0;

    /// The edit waiting on an answer, or nothing. See PendingEdit.
    std::shared_ptr<const PendingEdit> pending_edit;

    /// The benchmark run in progress or just ended, as the orchestrator
    /// publishes it: which models, which benchmarks, how far, how well. JSON
    /// as it comes, since nothing on this side reads it but the page.
    std::shared_ptr<const nlohmann::json> bench;
};

class AppState {
public:
    Snapshot snapshot() const;

    void set_mood(Mood mood, std::string status = {});

    void set_seat(const ExpertId& id, SeatPhase phase, float progress = 0.0F);
    void set_seat_progress(const ExpertId& id, float progress);

    /// Adopt the config's roster and recompute every seat from it,
    /// distinguishing a seat with no model from one whose file has gone
    /// missing. Touches the filesystem, so call it on a config change rather
    /// than per frame.
    ///
    /// This is also the only way the roster the UI draws is replaced, which is
    /// what makes adding an expert a config change like any other.
    void configure_seats(const Config& config);

    void set_resident(std::optional<ExpertId> id);

    /// What is in memory now. See Snapshot::local_models.
    void set_local_models(std::vector<LocalModel> models);

    /// Open a new turn and return its index.
    std::size_t begin_turn(std::string prompt, std::vector<TurnAttachment> attachments = {});

    /// Whether `turn` did something besides talk. See Turn::actions.
    bool acted(std::size_t turn) const;

    /// Append an already-finished turn, as `/resume` does. Its tokens are not
    /// added to the session total: they were spent in an earlier session and
    /// are already in the project total.
    void restore_turn(Turn turn);
    void set_route(std::size_t turn, RouteDecision route);
    void append_reply(std::size_t turn, std::string_view chunk);

    /// Append to a turn's reasoning. See Turn::reasoning.
    void append_reasoning(std::size_t turn, std::string_view chunk);

    /// Replace a turn's reply. Used when a round of generation turns out to
    /// have been a tool request rather than an answer.
    void set_reply(std::size_t turn, std::string text);

    /// Record something this turn did. See Turn::actions.
    void add_action(std::size_t turn, TurnAction action);

    /// The expert work is flowing to, or nothing between turns.
    void set_linked(std::optional<ExpertId> id);

    /// Whether the delegator is loaded and able to route. Either answer ends
    /// a load that was being reported.
    void set_delegator_ready(bool ready);

    /// The delegator is loading and is this far along, 0..1.
    void set_delegator_progress(float progress);

    /// The delegator is loading, and nothing says how far along.
    void set_delegator_loading();

    /// Why the delegator could not be loaded; empty clears it.
    void set_delegator_problem(std::string problem);
    void finish_turn(std::size_t turn, const GenerationStats& stats, long load_ms);

    /// Close a turn that failed, with why. `load_ms` is what it had waited for
    /// models to load by then, which on a slow disk is most of what it did.
    void fail_turn(std::size_t turn, std::string_view reason, long load_ms = 0);

    /// Throw one turn away.
    ///
    /// The transcript is the record of a conversation, and a record you cannot
    /// correct is a record you stop trusting -- a question asked badly, or an
    /// answer that went somewhere useless, is worth being able to remove rather
    /// than scroll past forever. The caller is responsible for putting the
    /// engine's own history back in step; see App::rebuild_history.
    void remove_turn(std::size_t turn);

    /// Throw `from` and everything after it away.
    ///
    /// What re-asking a question needs: the turns that followed were answers in
    /// a conversation that is about to be different, and leaving them would
    /// show the model's replies to a context it never saw.
    void truncate_turns(std::size_t from);

    /// Put an edit up for approval, or take it back down with nothing.
    void set_pending_edit(std::shared_ptr<const PendingEdit> edit);

    /// How full the context was on the last turn. See Snapshot::context_used.
    void set_context_used(int used, int size);

    /// Close a turn the user stopped.
    ///
    /// Apart from fail_turn because a stop is not a failure: nothing went
    /// wrong, there is nothing to explain, and the turn should read as one the
    /// user ended rather than one that broke. Reached when a stop lands during
    /// a model load, which is the one part of a turn that has no tokens to
    /// stop mid-flight. `load_ms` as fail_turn's.
    void cancel_turn(std::size_t turn, long load_ms = 0);

    /// Report the rate of the reply in flight. Called every few tokens by the
    /// engine, and reset to 0 when the turn ends.
    void set_live_rate(double tokens_per_second);

    /// Say what the turn is doing now, in place of whatever it said before.
    /// Its time goes on counting from the one before when the two are the
    /// same thing (the same kind and detail), so a file being written does
    /// not start again at every piece of it; `since` is set to now otherwise,
    /// when it is not given.
    void set_activity(Activity activity);

    /// More of a command's output, kept to the last few thousand bytes.
    void activity_output(std::string_view chunk);

    /// How far along the activity is, 0..1.
    void activity_progress(float progress);

    /// Nothing worth showing apart is going on.
    void clear_activity();

    /// Seed the project total from disk. Called once, at startup.
    void set_project_usage(TokenUsage usage);

    void add_notice(std::string notice);
    void clear_notices();
    void clear_turns();

    /// What the conversation on screen has cost: zero for a new one, its own
    /// totals for one reopened from history. Clears how full the context
    /// was, which is measured again by its next turn.
    void set_session_usage(TokenUsage usage);

    void set_busy(bool busy);
    bool busy() const;

    /// Publish a benchmark run's progress.
    void set_bench(std::shared_ptr<const nlohmann::json> bench);

private:
    /// Index of `id` in the current roster, or nullopt. Call with the lock
    /// held; it does not take one.
    std::optional<std::size_t> seat_index(const ExpertId& id) const;

    /// Turn `index`, ready to be changed: copied first when a frame still
    /// holds it, and given the next revision. Called with the lock held. A
    /// change that is not an addition to the end of what it said, thought or
    /// did sets its base to that revision (see Turn::base).
    Turn& writable(std::size_t index);

    /// Add a turn at the end with its first revision. Called with the lock held.
    std::size_t push_turn(Turn turn);

    mutable std::mutex                   mutex_;
    Mood                                 mood_ = Mood::Idle;
    std::string                          status_;
    std::int64_t                         status_since_ = 0;
    std::optional<Activity>              activity_;
    std::shared_ptr<const Roster>        roster_ =
        std::make_shared<const Roster>(Roster::bare());
    std::vector<SeatState>               seats_ =
        std::vector<SeatState>(roster_->size());
    std::optional<ExpertId>              resident_;
    std::vector<LocalModel>              local_models_;
    std::optional<ExpertId>              linked_;
    bool                                 delegator_ready_ = false;
    float                                delegator_progress_ = -1.0F;
    bool                                 delegator_unmeasured_ = false;
    std::string                          delegator_problem_;
    /// The newest version of each turn. One a frame still holds is copied
    /// before it is written to; see writable().
    std::vector<std::shared_ptr<Turn>>   turns_;
    std::uint64_t                        turn_clock_ = 0;
    std::vector<std::string>             notices_;
    bool                                 busy_ = false;
    std::shared_ptr<const nlohmann::json> bench_;
    std::shared_ptr<const PendingEdit>   pending_edit_;
    int                                  context_used_ = 0;
    int                                  context_size_ = 0;
    TokenUsage                           session_usage_;
    TokenUsage                           project_usage_;
    double                               live_rate_ = 0.0;
};

}  // namespace crucible
