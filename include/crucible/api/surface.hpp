// SPDX-License-Identifier: MIT
//
// The one door into Crucible.
//
// Everything an interface can ask the program to do goes through here, as JSON
// in and JSON out. The page in the window drives it through the webview
// bridge, and the Python orchestrator will drive it through a pipe. One
// surface rather than two, because two would drift: the day the window can do
// something the other cannot is the day "Crucible" stops meaning one thing.
//
// Strings rather than typed methods, and that is deliberate. A typed C++ API
// would need an adapter per caller -- one marshalling to the webview, one to a
// pipe -- and each adapter is a place for the three to disagree. A protocol
// has no adapters. It also means the obvious tools work: a request can be
// typed by hand, a session can be replayed from a log, and a new interface
// costs nothing to add.
//
// What this is not: it is not a network server. There is no port, no origin,
// no authentication, because nothing here is reachable from off the machine.
// The webview calls it in-process and Python is a child process on a pipe. If
// that ever changes, this comment is the thing to come back and argue with --
// a local-only program that quietly grew a listening socket would be a
// different promise than the one the README makes.
//
// Crucible does have a listening socket now, and this is still not it. The
// API server (serve/server.hpp) listens only once it is turned on in
// Settings, and on the network only when asked; it answers a model's
// completions in OpenAI's shape and nothing else, and no request it takes
// reaches this surface, the files or the tools.
#pragma once

#include <filesystem>
#include <unordered_set>
#include <mutex>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "crucible/session/shelf.hpp"
#include "crucible/app/update.hpp"
#include "crucible/config/config.hpp"
#include "crucible/engine/engine.hpp"
#include "crucible/engine/state.hpp"
#include "crucible/lab/pyenv.hpp"
#include "crucible/lab/trainer.hpp"
#include "crucible/runtime/builder.hpp"

namespace crucible {

namespace self {
class Rebuild;
}
namespace market {
class Downloads;
}
class Setup;
}  // namespace crucible

namespace crucible::api {

/// Whoever owns the session, as the surface sees them.
///
/// The surface is a vocabulary; this is what the words are about. Which
/// project is open, what the configuration is, what it means to change it --
/// those are facts and decisions that belong to the session, and the surface
/// asks rather than keeping a second copy that can go stale.
///
/// Every member has an answer that means "there is none here", so that a
/// surface can stand on nothing at all. That is not only for the tests: the
/// two installs are worth being able to drive before an engine exists, since
/// the moment you most need a runtime is the one where nothing can run yet.
class Host {
public:
    virtual ~Host() = default;

    // --- the long-lived things it owns ------------------------------------
    //
    // Pointers, null when there is none. Each is one thing the session owns
    // for its whole life, and the surface only ever borrows it for a call.

    virtual Engine*                engine() { return nullptr; }
    virtual AppState*              state() { return nullptr; }
    virtual lab::Trainer*          trainer() { return nullptr; }
    virtual RuntimeBuilder*        runtime_builder() { return nullptr; }
    virtual lab::pyenv::Installer* trainer_installer() { return nullptr; }

    /// What is being fetched for Crucible to run: its Python, the runtimes,
    /// the training environment. See app/setup.hpp.
    virtual Setup*                 setup() { return nullptr; }

    /// A rebuild of Crucible's own source. See app/self_source.hpp.
    virtual self::Rebuild*         rebuild() { return nullptr; }

    /// Models on their way from the Models tab. See market/downloads.hpp.
    virtual market::Downloads*     downloads() { return nullptr; }

    /// Updating to the newest release in place. See app/update.hpp.
    virtual update::Installer*     updater() { return nullptr; }

    /// Close the window, as its own close button does: what a restart into
    /// a rebuilt Crucible does once the new one has started.
    virtual void quit() {}

    /// Start this Crucible again, as it was started, and close this one:
    /// empty when under way, else why not. Only where there is a window to
    /// close; elsewhere it would open a second Crucible beside this one.
    virtual std::string restart() { return "this interface cannot start itself again"; }

    // --- the configuration -------------------------------------------------

    /// The configuration in force. A copy each time rather than a reference:
    /// the session replaces it when it changes, and a reference handed out
    /// here would be read while that happened.
    virtual Config config() const { return {}; }

    /// Apply a configuration: validate, save and hand it to the engine.
    /// Returns a reason it could not, or an empty string. The surface does
    /// not do this itself because what "apply" means -- re-resolving model
    /// paths, reconfiguring seats, writing the file -- is the session's.
    virtual std::string apply_config(Config) {
        return "the configuration cannot be changed from here";
    }

    // --- the project -------------------------------------------------------

    /// The trusted project directory, or an empty path when none is open.
    virtual std::filesystem::path project_root() const { return {}; }

    /// Open a project directory. Returns a reason it could not, or empty.
    /// May answer empty while still not having opened it: a directory that
    /// has not been trusted yet puts the question up instead, and the
    /// interface learns the answer from the next snapshot.
    virtual std::string open_project(const std::filesystem::path&) {
        return "no project can be opened from here";
    }

    /// The folder waiting to be trusted, or an empty path.
    ///
    /// Opening an untrusted directory does not open it -- it asks. An
    /// interface that did not know that would report success and then show
    /// the old project, which is the kind of silence that looks like a bug in
    /// the picker.
    virtual std::filesystem::path pending_trust() const { return {}; }

    /// Open the Scratchpad -- paths::scratchpad_dir(), made if it is not
    /// there -- as the project, for a prompt sent with none open. It is
    /// Crucible's own folder, so it is not asked about. Returns a reason it
    /// could not, or empty.
    virtual std::string open_scratchpad() { return "this interface has no projects"; }

    /// Put the conversation on screen away and start a new one in the same
    /// project. The one put away is in History, and in the recent chats.
    virtual std::string new_session() { return "this interface has no sessions"; }

    /// The id the conversation on screen is kept under, or empty.
    virtual std::string session_id() const { return {}; }

    /// What the conversation on screen is about, once it has been named.
    virtual std::string session_name() const { return {}; }

    /// How many conversations put away have been named since the session
    /// began. The page reads the recent chats again when it changes.
    virtual std::size_t names_filed() const { return 0; }

    /// What the experts made in the conversation on screen (see shelf.hpp),
    /// relative to project_root().
    virtual std::vector<shelf::Entry> shelf_entries() const { return {}; }

    /// How many times the shelf has changed. The page reads it again when
    /// this moves.
    virtual std::uint64_t shelf_revision() const { return 0; }

    /// Take `path` off the shelf and delete the file. Returns why it could
    /// not, or empty.
    virtual std::string shelf_remove(const std::string&) { return "this interface has no shelf"; }

    /// Answer it. True trusts the folder and opens it; false leaves both
    /// alone. Trust is granted once per directory and remembered.
    virtual void answer_trust(bool) {}

    /// Forget every trusted folder. Returns why it could not, or empty. A
    /// project already open stays open; the next folder opened is asked
    /// about again.
    virtual std::string clear_trust() { return "this interface keeps no trusted folders"; }

    // --- the transcript ----------------------------------------------------

    /// Load a stored conversation back into the transcript. Returns a reason
    /// it could not, or empty. The engine has to be told as well as the
    /// screen -- an expert that cannot see what is already on it would answer
    /// the next question with no idea what came before.
    virtual std::string open_session(const std::string&) {
        return "conversations cannot be reopened from here";
    }

    /// Delete a stored conversation of the project at `root`, for good. A
    /// chat's own scratch folder goes with its last conversation. Returns a
    /// reason it could not, or empty.
    virtual std::string delete_session(const std::string&, const std::filesystem::path&) {
        return "conversations cannot be deleted from here";
    }

    /// Ask a turn again, of this expert or of whoever the delegator picks,
    /// or take it off the transcript.
    ///
    /// Both rewrite what the expert can see as well as what is on screen, and
    /// both refuse while the engine is busy. False when this host cannot.
    virtual bool retry_turn(std::size_t, std::optional<ExpertId>) { return false; }
    virtual bool delete_turn(std::size_t) { return false; }

    // --- trying a fine-tune before keeping it ------------------------------
    //
    // `test_begin` seats the trained file so it can be asked something and
    // returns a reason it could not, or empty; `test_end` takes the seat
    // away; `keep` finishes the recipe and puts the model on the roster.
    // They are the session's because seating a model means reconfiguring
    // the engine, and what a configuration means is the session's to say.

    virtual std::string test_begin(const std::string&) {
        return "this build cannot seat a fine-tune";
    }
    virtual void        test_end() {}
    virtual std::string keep(const std::string&) {
        return "this build cannot keep a fine-tune";
    }

    // --- saying things and being told --------------------------------------

    /// A line for the interface to show: "Physics has joined the experts".
    virtual void say(std::string) {}

    /// What is known about newer versions of Crucible.
    virtual update::State update() const { return {}; }

    /// Poke whatever is drawing, from any thread.
    ///
    /// The installers run on threads of their own and report progress as
    /// they go. Without this the page would show the first line of a
    /// ten-minute compile until something else happened to redraw it.
    virtual void wake() {}
};

/// A request, opened and looked up but not yet answered.
///
/// It exists because of one question the window has to ask before it answers
/// anything: can this be done somewhere other than the thread that draws? See
/// Surface::prepare.
struct Prepared {
    /// True when the answer may be worked out on any thread.
    bool background = false;

    /// What was asked for, to name it by when it took too long.
    std::string name;

    /// Everything else, which is nobody's business but the surface's.
    struct Impl;
    std::shared_ptr<const Impl> impl;
};

/// Turns one JSON request into one JSON reply. Never throws.
///
/// Requests are `{"id": 1, "method": "submit", "params": {...}}`. `id` is
/// echoed back and is the caller's to choose; `params` may be omitted for the
/// methods that take none.
///
/// Replies are `{"id": 1, "ok": true, "result": ...}` or
/// `{"id": 1, "ok": false, "error": "what went wrong"}`. A reply always has
/// the same shape, including for malformed input, so a caller never has to
/// parse two formats to find out it made a mistake.
/// Seat a new expert: on the roster, sampling the way every seat does, its
/// model one on this machine (`model`) or a provider's, and examples written
/// for the delegator to route on. What New expert does, and what keeping a
/// fine-tune does. Empty when it was seated, otherwise why not.
std::string add_expert(Host& host, const std::string& name, const std::string& blurb,
                       const std::string& model, const std::string& provider = {});

/// The transcript as the page is sent it.
///
/// A turn the page was already sent goes as a stub naming its revision, and
/// the page puts back the one it kept (ui/shell.js); a turn that is new or
/// has changed goes whole. A long conversation was sent entire up to thirty
/// times a second while one reply streamed at its end. When the page cannot
/// put a stub back, after it was reloaded, it asks for every turn whole in
/// the next push ("page.resend").
class PageTurns {
public:
    /// The turns as a JSON array, as text. With `grown`, a turn that has
    /// gone further since the page was sent it (the reply still arriving, a
    /// token at a time) goes as what it adds: `from` the revision the
    /// page has, `reply_add` and `reasoning_add` the text since, its actions
    /// from `actions_from` on, and its small parts whole. A reply was sent
    /// whole up to thirty times a second while it streamed, its thinking
    /// and every file it wrote with it. Only for a page that puts one back
    /// (ui/shell.js, resolveTurns).
    std::string turns_json(const TurnList& turns, bool grown = false);

    /// The page has lost what it was sent: it was reloaded, or a push named
    /// a turn it did not have. Every turn of the next push goes whole, since
    /// one sent as what it adds to a turn the page let go of would be lost
    /// again, and the next after it, for as long as a reply streamed.
    void resend();

    /// A turn as the page was last sent it, as much as the next push needs
    /// to send it as what it adds: numbers, not the turn. Holding the turn
    /// kept a second owner on the one still arriving until the next push,
    /// and the state copied it whole for the next token (AppState::writable).
    struct Sent {
        std::uint64_t revision  = 0;
        std::uint64_t base      = 0;   ///< see Turn::base
        std::size_t   reply     = 0;   ///< bytes of it
        std::size_t   reasoning = 0;   ///< bytes of it
        std::size_t   actions   = 0;
    };

private:
    std::mutex                        mutex_;
    std::unordered_set<std::uint64_t> sent_;

    /// The turns as last sent, by place, for a page that puts back what a
    /// turn adds (`grown`); empty for one that does not.
    std::vector<Sent> last_;
};

/// The large parts of the snapshot as the page was last sent them: an edit
/// waiting on an answer, a benchmark run.
///
/// Each is published whole and never changed after, so the same pointer is
/// the same part. One the page was sent last time is left out of the next
/// push and named in its "same", and the page keeps the one it has
/// (ui/shell.js): a large part was sent whole up to thirty times a second,
/// for a status line that moved beside it.
class PageParts {
public:
    /// Take out of `frame` the parts the page has already, and name them.
    nlohmann::json keep(Snapshot& frame);

private:
    std::mutex                            mutex_;
    std::shared_ptr<const PendingEdit>    edit_;
    std::shared_ptr<const nlohmann::json> bench_;
};

class Surface {
public:
    explicit Surface(Host& host) : host_(host) {}

    /// Answer `request`. The whole thing, on the calling thread.
    std::string handle(std::string_view request);

    /// The same in two steps, for a caller with a thread it must not block.
    ///
    /// A method is one of two kinds. Most *act*: they touch the session, and
    /// so they run on the session's thread, and they are quick. A few only
    /// *look something up* -- which models are on disk, what a provider
    /// offers, whether Python can see the cards -- and those can take seconds
    /// and touch nothing. `prepare` reads the request on the session's thread
    /// and takes a copy of what a lookup is allowed to know; `run` then
    /// answers it, on any thread at all when `background` is set.
    ///
    /// The two kinds are different function types underneath, so a lookup
    /// cannot reach the session by accident: it is never handed one.
    Prepared    prepare(std::string_view request);
    std::string run(const Prepared& prepared);

    /// `run`, for an action, with the slow end of it left over: a file to
    /// copy, gigabytes to delete. `text` is the answer, unless there is a
    /// `rest`, and then that is what gives it, called once and on any thread.
    /// `run` does both where it is called.
    struct Started {
        std::string                  text;
        std::function<std::string()> rest;
    };
    Started start(const Prepared& prepared);

    /// The state an interface draws, as JSON text: the engine's snapshot and
    /// what the session knows that the engine does not.
    ///
    /// Exposed on its own because it is the one thing worth having outside a
    /// request -- the window pushes it to the page whenever the engine wakes
    /// it, rather than the page polling.
    std::string snapshot();

    /// The same for the window's own page, with the turns it already has
    /// sent as stubs and the large parts it already has left out. See
    /// PageTurns and PageParts. `grown` sends the turn still arriving as what
    /// it adds, for a page that puts it back together.
    std::string page_snapshot(bool grown = false);

    /// Every method this build understands, for `methods` and for the tests
    /// that keep the documentation honest.
    static std::vector<std::string> methods();

private:
    /// Everything snapshot() says, as JSON: `with_turns` false leaves the
    /// transcript out for page_snapshot to add its own way.
    nlohmann::json state_json(bool with_turns);
    nlohmann::json state_json_of(const Snapshot& frame, bool with_turns);

    Host&                      host_;
    std::shared_ptr<PageTurns> page_turns_ = std::make_shared<PageTurns>();
    std::shared_ptr<PageParts> page_parts_ = std::make_shared<PageParts>();
};

/// The engine's half of the snapshot, as JSON text.
///
/// What `Surface::snapshot` starts from, and separately useful because it
/// needs no session: it is a pure function of the state it is given.
std::string snapshot_json(const Snapshot& snapshot);

}  // namespace crucible::api
