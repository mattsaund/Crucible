// SPDX-License-Identifier: MIT
//
// Per-project session history on disk.
#include "crucible/session/store.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <functional>
#include <iomanip>
#include <sstream>
#include <string_view>
#include <system_error>

#include <nlohmann/json.hpp>

#include "crucible/config/paths.hpp"
#include "crucible/util/format.hpp"
#include "crucible/util/platform.hpp"

namespace crucible {
namespace {

using json = nlohmann::json;

/// A stable, readable folder name for a project path.
///
/// The slug makes the directory browsable by a human; the hash is what makes
/// it correct, since two different checkouts can easily end their paths with
/// the same word. FNV-1a is used rather than anything cryptographic because
/// this is a lookup key, not a secret.
std::string project_key(const std::filesystem::path& root) {
    std::uint64_t hash = 1469598103934665603ULL;
    for (const char c : root.string()) {
        hash ^= static_cast<unsigned char>(c);
        hash *= 1099511628211ULL;
    }

    std::string slug = root.filename().string();
    if (slug.empty()) {
        slug = "root";
    }
    for (char& c : slug) {
        const bool safe = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                          (c >= '0' && c <= '9') || c == '-' || c == '_';
        if (!safe) {
            c = '-';
        }
    }
    if (slug.size() > 40) {
        slug.resize(40);
    }

    char suffix[17] = {};
    std::snprintf(suffix, sizeof(suffix), "%016llx", static_cast<unsigned long long>(hash));
    return slug + "-" + std::string(suffix, 8);
}

std::string timestamp_id() {
    const std::time_t now = std::time(nullptr);
    std::tm parts = util::local_time(now);
    char buffer[32] = {};
    std::strftime(buffer, sizeof(buffer), "%Y%m%d-%H%M%S", &parts);
    return buffer;
}

std::string display_time(const std::string& id) {
    // Ids are "20260830-142530"; turn one back into something readable rather
    // than storing the same instant twice.
    if (id.size() < 15) {
        return id;
    }
    return id.substr(0, 4) + "-" + id.substr(4, 2) + "-" + id.substr(6, 2) + " " +
           id.substr(9, 2) + ":" + id.substr(11, 2);
}

/// Seconds since the epoch for a session id, for "3 hours ago".
std::time_t id_to_time(const std::string& id) {
    if (id.size() < 15) {
        return 0;
    }
    std::tm parts{};
    std::istringstream stream(id);
    stream >> std::get_time(&parts, "%Y%m%d-%H%M%S");
    if (stream.fail()) {
        return 0;
    }
    parts.tm_isdst = -1;
    return std::mktime(&parts);
}

json usage_to_json(const TokenUsage& usage) {
    return json{
        {"input_tokens", usage.input_tokens},
        {"output_tokens", usage.output_tokens},
        {"turns", usage.turns},
        {"output_ms", usage.output_ms},
    };
}

TokenUsage usage_from_json(const json& obj) {
    TokenUsage usage;
    if (!obj.is_object()) {
        return usage;
    }
    usage.input_tokens  = obj.value("input_tokens", std::uint64_t{0});
    usage.output_tokens = obj.value("output_tokens", std::uint64_t{0});
    usage.turns         = obj.value("turns", std::uint64_t{0});
    usage.output_ms     = obj.value("output_ms", 0.0);
    return usage;
}

/// How much of what a turn's actions produced is kept with it: an action's
/// diff or output when it is no longer than this, up to this much a turn.
constexpr std::size_t kActionBytes        = 12 * 1024;
constexpr std::size_t kActionBytesPerTurn = 48 * 1024;

json turn_to_json(const Turn& turn) {
    json entry{
        {"prompt", turn.prompt},
        {"reply", turn.reply},
        {"prompt_tokens", turn.prompt_tokens},
        {"output_tokens", turn.output_tokens},
        {"tokens_per_second", turn.tokens_per_second},
        {"load_ms", turn.load_ms},
        // One still running is one that was cut off, if this is the last that
        // is heard of it: see save.
        {"canceled", turn.canceled || turn.streaming},
        {"failed", turn.failed},
    };
    if (turn.interrupted || turn.streaming) {
        entry["interrupted"] = true;
    }
    // Kept for the transcript, so a reopened conversation's thinking can be
    // opened again. Never sent back to the model: see Turn::reasoning.
    if (!turn.reasoning.empty()) {
        entry["reasoning"] = turn.reasoning;
    }
    if (!turn.attachments.empty()) {
        json attachments = json::array();
        for (const TurnAttachment& one : turn.attachments) {
            attachments.push_back(json{{"path", one.path}, {"name", one.name},
                                       {"label", one.label}, {"kind", one.kind}});
        }
        entry["attachments"] = std::move(attachments);
    }
    if (!turn.actions.empty()) {
        // What the turn did, so that a conversation opened again shows it.
        // Each one's line always, and its diff or output while there is room:
        // a session is written whole each time a turn ends.
        json        actions = json::array();
        std::size_t room    = kActionBytesPerTurn;
        for (const TurnAction& action : turn.actions) {
            json one{{"summary", action.summary}};
            if (!action.body.empty() && action.body.size() <= std::min(room, kActionBytes)) {
                one["body"] = action.body;
                room -= action.body.size();
                if (!action.language.empty()) {
                    one["language"] = action.language;
                }
            }
            if (!action.picture.empty()) {
                one["picture"] = action.picture;
            }
            if (action.thought_at != std::string::npos) {
                one["thought_at"] = action.thought_at;
            }
            actions.push_back(std::move(one));
        }
        entry["actions"] = std::move(actions);
    }
    if (turn.route) {
        entry["route"] = json{
            {"expert", turn.route->expert},
            {"confidence", turn.route->confidence},
            {"source", std::string(route_source_name(turn.route->source))},
            {"detail", turn.route->detail},
        };
    }
    return entry;
}

Turn turn_from_json(const json& entry) {
    Turn turn;
    turn.prompt            = entry.value("prompt", "");
    turn.reply             = entry.value("reply", "");
    turn.reasoning         = entry.value("reasoning", "");
    // A "build" a turn may still carry, from when a message could become one,
    // is read by nothing: the turn opens as what the build left, its reply.
    // Absent from chats saved before it was kept, which read as none: the
    // line under such a reply says nothing of what went in, as it did.
    turn.prompt_tokens     = entry.value("prompt_tokens", 0);
    turn.output_tokens     = entry.value("output_tokens", 0);
    turn.tokens_per_second = entry.value("tokens_per_second", 0.0);
    turn.load_ms           = entry.value("load_ms", 0L);
    turn.canceled         = entry.value("canceled", false);
    turn.failed            = entry.value("failed", false);
    turn.interrupted       = entry.value("interrupted", false);

    if (const auto attachments = entry.find("attachments");
        attachments != entry.end() && attachments->is_array()) {
        for (const json& one : *attachments) {
            if (one.is_object()) {
                turn.attachments.push_back({one.value("path", ""), one.value("name", ""),
                                            one.value("label", ""), one.value("kind", "file")});
            }
        }
    }

    if (const auto actions = entry.find("actions"); actions != entry.end() && actions->is_array()) {
        for (const json& one : *actions) {
            if (one.is_object()) {
                turn.actions.push_back(TurnAction{one.value("summary", ""), one.value("body", ""),
                                                  one.value("language", ""), one.value("picture", ""),
                                                  one.value("thought_at", std::string::npos)});
            }
        }
    }

    if (const auto route = entry.find("route"); route != entry.end() && route->is_object()) {
        RouteDecision decision;
        // The id is stored verbatim and read back verbatim, with no check
        // that it still names a seat. A conversation with an expert that has
        // since been ejected is history, and history is what it was, not what
        // the expert list happens to hold today; the transcript shows the id
        // when the name is gone.
        decision.expert = route->value("expert", std::string{});
        decision.confidence = route->value("confidence", 0.0F);
        decision.detail     = route->value("detail", "");
        // Restore how it was actually routed. Defaulting this would relabel
        // every resumed turn as one the delegator declined, which is a
        // different -- and untrue -- claim about the history.
        decision.source = route_source_from_name(route->value("source", ""));
        turn.route      = decision;
    }
    return turn;
}

}  // namespace

// ---------------------------------------------------------------------------
// Project
// ---------------------------------------------------------------------------

Project Project::at(const std::filesystem::path& root) {
    // Normalized, so that /home/me/proj and /home/me/proj/ are one project
    // rather than two histories that never see each other.
    std::error_code ec;
    std::filesystem::path resolved = std::filesystem::weakly_canonical(root, ec);
    if (ec || resolved.empty()) {
        resolved = root;
    }

    Project project;
    project.root = resolved;
    project.name = resolved.filename().string();
    if (project.name.empty()) {
        project.name = resolved.string();
    }
    project.dir = paths::projects_dir() / project_key(resolved);
    return project;
}

Project Project::current() {
    std::error_code ec;
    std::filesystem::path cwd = std::filesystem::current_path(ec);
    if (ec) {
        cwd = ".";
    }
    return Project::at(cwd);
}

namespace {

std::filesystem::path recent_file() {
    return paths::projects_dir() / "recent.json";
}

}  // namespace

std::vector<Project> recent_projects(std::size_t limit) {
    std::vector<Project> found;
    json doc;
    try {
        std::ifstream in(recent_file());
        if (!in) {
            return found;
        }
        in >> doc;
    } catch (const json::exception&) {
        return found;  // a corrupt list is an empty list, not a failure
    }
    if (!doc.is_array()) {
        return found;
    }

    for (const json& entry : doc) {
        if (!entry.is_string()) {
            continue;
        }
        const std::filesystem::path root = entry.get<std::string>();
        std::error_code ec;
        // Dropped rather than shown grayed out. A list whose entries open onto
        // nothing is worse than a short one -- and one that offers System32,
        // remembered by an older version, is worse than either.
        if (!std::filesystem::is_directory(root, ec) || !is_project_place(root)) {
            continue;
        }
        found.push_back(Project::at(root));
        if (found.size() >= limit) {
            break;
        }
    }
    return found;
}

bool is_scratch(const std::filesystem::path& root) {
    if (root.empty()) {
        return false;
    }
    std::error_code ec;
    const std::filesystem::path scratch = std::filesystem::weakly_canonical(paths::scratchpad_dir(), ec);
    const std::filesystem::path here    = std::filesystem::weakly_canonical(root, ec);
    const auto mismatch = std::mismatch(scratch.begin(), scratch.end(), here.begin(), here.end());
    return mismatch.first == scratch.end();
}

namespace {

/// `inner` is `outer` or somewhere under it, compared as paths -- and on
/// Windows without regard to case, which is how its filesystem compares them.
bool within(const std::filesystem::path& inner, const std::filesystem::path& outer) {
    if (outer.empty()) {
        return false;
    }
    auto i = inner.begin();
    for (auto o = outer.begin(); o != outer.end(); ++o, ++i) {
        if (o->empty()) {
            continue;   // a trailing separator
        }
        if (i == inner.end()) {
            return false;
        }
#if defined(_WIN32)
        if (format::to_lower(i->string()) != format::to_lower(o->string())) {
            return false;
        }
#else
        if (*i != *o) {
            return false;
        }
#endif
    }
    return true;
}

bool same_place(const std::filesystem::path& a, const std::filesystem::path& b) {
    return !a.empty() && !b.empty() && within(a, b) && within(b, a);
}

std::filesystem::path canonical_or_as_is(const std::filesystem::path& path) {
    std::error_code ec;
    std::filesystem::path out = std::filesystem::weakly_canonical(path, ec);
    return ec || out.empty() ? path : out;
}

}  // namespace

bool is_project_place(const std::filesystem::path& root) {
    if (root.empty()) {
        return false;
    }
    const std::filesystem::path here = canonical_or_as_is(root);

    // A drive or the filesystem's root, and the home folder itself: nobody's
    // project is everything they own.
    if (here == here.root_path() || same_place(here, canonical_or_as_is(paths::home_dir()))) {
        return false;
    }

    // Crucible's own: where it keeps data and settings, and where it is
    // installed -- the folder its program is in, and the prefix above a bin/.
    for (const std::filesystem::path& own : {paths::data_dir(), paths::config_dir()}) {
        if (within(here, canonical_or_as_is(own))) {
            return false;
        }
    }
    if (const std::filesystem::path program = util::executable_path(); !program.empty()) {
        std::filesystem::path installed = canonical_or_as_is(program.parent_path());
        if (installed.filename() == "bin" || installed.filename() == "MacOS") {
            installed = installed.parent_path();
        }
        if (installed.filename() == "Contents") {
            installed = installed.parent_path();   // the .app bundle
        }
        if (within(here, installed)) {
            return false;
        }
    }

    // The system's own folders: the places themselves and everything in them.
#if defined(_WIN32)
    for (const char* variable : {"SystemRoot", "windir", "ProgramFiles", "ProgramFiles(x86)",
                                 "ProgramW6432", "ProgramData"}) {
        if (const char* value = std::getenv(variable); value != nullptr && *value != '\0') {
            if (within(here, canonical_or_as_is(value))) {
                return false;
            }
        }
    }
#elif defined(__APPLE__)
    // /etc, /var and /tmp are links into /private, and canonical paths are
    // compared: the system's parts of it are refused, not all of it -- the
    // per-user temporary folders are under /private/var too.
    for (const char* system : {"/System", "/Library", "/usr", "/bin", "/sbin", "/private/etc",
                               "/private/var/db", "/private/var/root", "/private/var/log",
                               "/cores", "/dev", "/opt/homebrew"}) {
        if (within(here, system)) {
            return false;
        }
    }
    for (const char* only : {"/Applications", "/Users", "/Volumes", "/private", "/private/var",
                             "/private/tmp"}) {
        if (same_place(here, only)) {
            return false;
        }
    }
#else
    for (const char* system : {"/usr", "/etc", "/bin", "/sbin", "/lib", "/lib32", "/lib64",
                               "/boot", "/dev", "/proc", "/sys", "/run", "/var", "/snap"}) {
        if (within(here, system)) {
            return false;
        }
    }
    for (const char* only : {"/home", "/opt", "/tmp", "/mnt", "/media", "/srv", "/root"}) {
        if (same_place(here, only)) {
            return false;
        }
    }
#endif
    return true;
}

void remember_project(const std::filesystem::path& root) {
    if (!is_project_place(root)) {
        return;
    }
    const Project project = Project::at(root);

    // Every one remembered stays remembered, there or not: a project on a
    // drive that is not plugged in today is listed again when it is. The
    // list shown is what is there (recent_projects); the file is all of it.
    std::vector<std::string> paths{project.root.string()};
    try {
        std::ifstream in(recent_file());
        json doc;
        if (in) {
            in >> doc;
        }
        if (doc.is_array()) {
            for (const json& entry : doc) {
                if (entry.is_string() && std::filesystem::path(entry.get<std::string>()) != project.root) {
                    paths.push_back(entry.get<std::string>());
                }
            }
        }
    } catch (const json::exception&) {
        // a corrupt list is started again from this one
    }
    if (paths.size() > 32) {
        paths.resize(32);
    }

    std::error_code ec;
    std::filesystem::create_directories(paths::projects_dir(), ec);
    std::ofstream out(recent_file());
    if (out) {
        out << json(paths).dump(2, ' ', false, nlohmann::json::error_handler_t::replace) << '\n';
    }
}

void forget_project(const std::filesystem::path& root) {
    json doc;
    try {
        std::ifstream in(recent_file());
        if (!in) {
            return;
        }
        in >> doc;
    } catch (const json::exception&) {
        return;
    }
    if (!doc.is_array()) {
        return;
    }
    const std::filesystem::path gone = canonical_or_as_is(root);
    json kept = json::array();
    for (const json& entry : doc) {
        if (entry.is_string() && !same_place(canonical_or_as_is(entry.get<std::string>()), gone)) {
            kept.push_back(entry);
        }
    }
    std::ofstream out(recent_file());
    if (out) {
        out << kept.dump(2, ' ', false, nlohmann::json::error_handler_t::replace) << '\n';
    }
}

// ---------------------------------------------------------------------------
// SessionSummary
// ---------------------------------------------------------------------------

std::string SessionSummary::when() const {
    const std::time_t then = id_to_time(id);
    if (then == 0) {
        return started_at;
    }

    const std::time_t now = std::time(nullptr);
    const long seconds = static_cast<long>(std::difftime(now, then));
    if (seconds < 60)    { return "just now"; }
    if (seconds < 3600)  { return std::to_string(seconds / 60) + " min ago"; }
    if (seconds < 86400) {
        const long hours = seconds / 3600;
        return std::to_string(hours) + (hours == 1 ? " hour ago" : " hours ago");
    }
    if (seconds < 172800) { return "yesterday"; }
    if (seconds < 604800) { return std::to_string(seconds / 86400) + " days ago"; }
    return started_at.substr(0, 10);
}

// ---------------------------------------------------------------------------
// SessionStore
// ---------------------------------------------------------------------------

SessionStore::SessionStore(Project project) : project_(std::move(project)) {
    begin_new_session();
}

void SessionStore::begin_new_session() {
    session_id_ = timestamp_id();
    counted_    = TokenUsage{};
    name_.clear();
    shelf_.clear();
}

void SessionStore::adopt(std::string id) {
    session_id_ = std::move(id);
    // Whatever that session already spent has been folded into the project
    // total once. Recording it here stops the next save adding it again.
    std::vector<Turn> turns;
    TokenUsage usage;
    std::string error;
    if (load(session_id_, turns, usage, error)) {
        counted_ = usage;
    } else {
        counted_ = TokenUsage{};
    }
    // And its name and its shelf, so the next save keeps them.
    name_.clear();
    shelf_.clear();
    std::ifstream in(session_file(session_id_));
    const json document = json::parse(in, nullptr, /*allow_exceptions=*/false);
    if (document.is_object()) {
        name_ = document.value("name", "");
        if (const auto kept = document.find("shelf"); kept != document.end()) {
            shelf_ = shelf::from_json(*kept);
        }
    }
}

std::filesystem::path SessionStore::session_file(const std::string& id) const {
    return project_.dir / "sessions" / (id + ".json");
}

std::filesystem::path SessionStore::totals_file() const {
    return project_.dir / "usage.json";
}

namespace {

/// Whether a turn is worth a place in the history. An answer is. So is what
/// was done on the way to one, however it ended: a turn stopped after it had
/// written half a project is the only record of what it wrote. A turn that
/// failed and did nothing is noise -- its "reply" is the error that stopped
/// it. One still running is kept from its first moment, marked as cut off,
/// and written over by what it comes to.
bool worth_keeping(const Turn& turn) {
    return turn.streaming || !turn.actions.empty() || turn.interrupted || (!turn.failed && !turn.reply.empty());
}

/// The turns worth keeping, as they are written.
template <typename Turns>
json stored_turns_of(const Turns& turns) {
    json stored = json::array();
    for (const Turn& turn : turns) {
        if (worth_keeping(turn)) {
            stored.push_back(turn_to_json(turn));
        }
    }
    return stored;
}

/// What a reply had said when it was cut off: all of it, up to a call it was
/// still writing. That one was never made, and half a file under WRITE: reads
/// as one that was. By the line it opens with: a call with no end is none to
/// tools::parse_tool_call.
std::string said_by_then(const std::string& reply) {
    std::size_t at = 0;
    while (at < reply.size()) {
        const std::string_view line = std::string_view(reply).substr(std::min(reply.find_first_not_of(" \t", at), reply.size()));
        for (const std::string_view call : {"WRITE:", "EDIT:", "RUN:", "RUN bash:", "RUN powershell:", "PYTHON:"}) {
            if (line.substr(0, call.size()) == call) {
                return format::trim(reply.substr(0, at));
            }
        }
        const std::size_t end = reply.find('\n', at);
        at = end == std::string::npos ? reply.size() : end + 1;
    }
    return format::trim(reply);
}

/// A turn Crucible went away in the middle of, as its expert is given it: that
/// it was cut off, what it had done, and what it had said, which comes last
/// because that is where it goes on from.
std::string cut_off(const Turn& turn) {
    const std::string said = said_by_then(turn.reply);
    if (turn.actions.empty()) {
        return said.empty() ? "(Cut off before it was answered.)" : "(Cut off before it was finished.)\n\n" + said;
    }
    // The last of them: where it had got to is what matters.
    constexpr std::size_t kMost = 30;
    const std::size_t     from  = turn.actions.size() > kMost ? turn.actions.size() - kMost : 0;
    std::string           out   = "(Cut off before it was finished. Done by then:";
    if (from > 0) {
        out += "\n- " + std::to_string(from) + " steps before these";
    }
    for (std::size_t i = from; i < turn.actions.size(); ++i) {
        out += "\n- " + turn.actions[i].summary;
    }
    out += ")";
    return said.empty() ? out : out + "\n\n" + said;
}

}  // namespace

std::vector<ChatMessage> history_of(const TurnList& turns) {
    std::vector<ChatMessage> history;
    for (const Turn& turn : turns) {
        const bool answered = !turn.failed && !turn.canceled && !turn.reply.empty();
        if (!answered && !turn.interrupted) {
            continue;
        }
        history.push_back({"user", attach::recalled(turn.attachments) + turn.prompt});
        history.push_back({"assistant", answered ? turn.reply : cut_off(turn)});
    }
    return history;
}

bool SessionStore::save(const std::vector<Turn>& turns, const TokenUsage& usage,
                        std::string& error) {
    return save_stored(stored_turns_of(turns), usage, error);
}

bool SessionStore::save(const TurnList& turns, const TokenUsage& usage, std::string& error) {
    return save_stored(stored_turns_of(turns), usage, error);
}

bool SessionStore::save_stored(const json& stored_turns, const TokenUsage& usage,
                               std::string& error) {
    if (stored_turns.empty()) {
        // Nothing worth a file: none yet, or the last turn was just deleted --
        // and then the file that still holds it goes too, or the turn came
        // back the next time the chat was opened.
        std::error_code gone;
        std::filesystem::remove(session_file(session_id_), gone);
        return true;
    }

    std::error_code ec;
    std::filesystem::create_directories(session_file(session_id_).parent_path(), ec);
    if (ec) {
        error = "could not create " + project_.dir.string() + ": " + ec.message();
        return false;
    }

    json document{
        {"version", 1},
        {"id", session_id_},
        {"project", project_.root.string()},
        {"started_at", display_time(session_id_)},
        {"usage", usage_to_json(usage)},
        {"turns", stored_turns},
    };
    if (!name_.empty()) {
        document["name"] = name_;
    }
    if (!shelf_.empty()) {
        document["shelf"] = shelf::to_json(shelf_);
    }

    // Write beside the target and rename, so an interrupted save cannot leave
    // a truncated session behind in place of a good one.
    const std::filesystem::path target = session_file(session_id_);
    if (!util::write_file_atomically(
            target, document.dump(1, '\t', false, nlohmann::json::error_handler_t::replace) + '\n',
            error)) {
        return false;
    }

    // Fold in only what is new since the last save.
    TokenUsage delta;
    delta.input_tokens  = usage.input_tokens  - std::min(usage.input_tokens,  counted_.input_tokens);
    delta.output_tokens = usage.output_tokens - std::min(usage.output_tokens, counted_.output_tokens);
    delta.turns         = usage.turns         - std::min(usage.turns,         counted_.turns);
    delta.output_ms     = std::max(0.0, usage.output_ms - counted_.output_ms);
    update_project_total(delta);
    counted_ = usage;
    return true;
}

std::vector<SessionSummary> SessionStore::list(std::size_t limit) const {
    std::vector<SessionSummary> sessions;
    const std::filesystem::path dir = project_.dir / "sessions";

    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) {
        return sessions;
    }

    for (const std::filesystem::directory_entry& entry :
         std::filesystem::directory_iterator(dir, ec)) {
        if (entry.path().extension() != ".json") {
            continue;
        }
        std::ifstream in(entry.path());
        if (!in) {
            continue;
        }
        const json document = json::parse(in, nullptr, /*allow_exceptions=*/false);
        if (!document.is_object()) {
            continue;
        }

        SessionSummary summary;
        summary.id         = document.value("id", entry.path().stem().string());
        summary.started_at = document.value("started_at", display_time(summary.id));
        summary.usage      = usage_from_json(document.value("usage", json::object()));
        summary.file       = entry.path();
        summary.name       = document.value("name", "");
        summary.project    = document.value("project", project_.root.string());

        if (const auto turns = document.find("turns"); turns != document.end() && turns->is_array()) {
            summary.turns = static_cast<int>(turns->size());
            if (!turns->empty()) {
                summary.title = turns->front().value("prompt", "");
            }
        }

        // One line, whatever the prompt was: newlines would break the picker's
        // row layout, and a long prompt would push the columns off screen.
        std::replace(summary.title.begin(), summary.title.end(), '\n', ' ');
        summary.title = format::trim(summary.title);
        if (summary.title.size() > 72) {
            summary.title = summary.title.substr(0, 69) + "...";
        }
        if (summary.title.empty()) {
            summary.title = "(no prompt)";
        }

        sessions.push_back(std::move(summary));
    }

    // Ids sort chronologically because they are timestamps, so newest first is
    // a plain reverse sort.
    std::sort(sessions.begin(), sessions.end(),
              [](const SessionSummary& a, const SessionSummary& b) { return a.id > b.id; });
    if (sessions.size() > limit) {
        sessions.resize(limit);
    }
    return sessions;
}

bool SessionStore::load(const std::string& id, std::vector<Turn>& turns, TokenUsage& usage,
                        std::string& error) const {
    std::ifstream in(session_file(id));
    if (!in) {
        error = "no session " + id + " for this project";
        return false;
    }

    const json document = json::parse(in, nullptr, /*allow_exceptions=*/false);
    if (!document.is_object()) {
        error = "session " + id + " is not readable";
        return false;
    }

    turns.clear();
    if (const auto stored = document.find("turns"); stored != document.end() && stored->is_array()) {
        for (const json& entry : *stored) {
            turns.push_back(turn_from_json(entry));
        }
    }
    usage = usage_from_json(document.value("usage", json::object()));
    return true;
}

bool SessionStore::rename(const std::string& id, const std::string& name, std::string& error) const {
    const std::filesystem::path file = session_file(id);
    json document;
    {
        std::ifstream in(file);
        if (!in) {
            error = "no session " + id + " for this project";
            return false;
        }
        document = json::parse(in, nullptr, /*allow_exceptions=*/false);
    }
    if (!document.is_object()) {
        error = "session " + id + " is not readable";
        return false;
    }
    document["name"] = name;
    return util::write_file_atomically(
        file, document.dump(1, '\t', false, nlohmann::json::error_handler_t::replace) + '\n', error);
}

std::vector<SessionSummary> recent_chats(std::size_t limit) {
    std::vector<SessionSummary> chats;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(paths::projects_dir(), ec), end; !ec && it != end;
         it.increment(ec)) {
        const std::filesystem::path sessions = it->path() / "sessions";
        std::error_code each;
        if (!std::filesystem::is_directory(sessions, each)) {
            continue;
        }
        // The newest few by name -- ids are timestamps -- and only those read.
        std::vector<std::filesystem::path> files;
        for (std::filesystem::directory_iterator f(sessions, each), stop; !each && f != stop;
             f.increment(each)) {
            if (f->path().extension() == ".json") {
                files.push_back(f->path());
            }
        }
        std::sort(files.begin(), files.end(), std::greater<>());
        if (files.size() > limit) {
            files.resize(limit);
        }
        for (const std::filesystem::path& file : files) {
            std::ifstream in(file);
            const json document = json::parse(in, nullptr, /*allow_exceptions=*/false);
            if (!document.is_object()) {
                continue;
            }
            SessionSummary summary;
            summary.id      = document.value("id", file.stem().string());
            summary.name    = document.value("name", "");
            summary.project = document.value("project", "");
            summary.file    = file;
            std::error_code there;
            if (summary.project.empty() || !std::filesystem::is_directory(summary.project, there)
                || !is_project_place(summary.project)) {
                continue;   // gone, or System32 from an older version's start
            }
            if (const auto turns = document.find("turns"); turns != document.end() && turns->is_array()) {
                summary.turns = static_cast<int>(turns->size());
                if (!turns->empty()) {
                    summary.title = turns->front().value("prompt", "");
                }
            }
            std::replace(summary.title.begin(), summary.title.end(), '\n', ' ');
            summary.title = format::trim(summary.title);
            if (summary.title.size() > 72) {
                summary.title = summary.title.substr(0, 69) + "...";
            }
            chats.push_back(std::move(summary));
        }
    }
    std::sort(chats.begin(), chats.end(),
              [](const SessionSummary& a, const SessionSummary& b) { return a.id > b.id; });
    if (chats.size() > limit) {
        chats.resize(limit);
    }
    return chats;
}

bool SessionStore::remove(const std::string& id, std::string& error) const {
    // An id is a timestamp, and it becomes a file name: nothing in it may
    // reach outside the sessions folder.
    const bool plain = !id.empty() && std::all_of(id.begin(), id.end(), [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_';
    });
    if (!plain) {
        error = "no session called " + id;
        return false;
    }
    std::error_code ec;
    if (!std::filesystem::remove(session_file(id), ec) || ec) {
        error = "could not delete session " + id;
        return false;
    }
    return true;
}

void SessionStore::update_project_total(const TokenUsage& delta) const {
    if (delta.total_tokens() == 0 && delta.turns == 0) {
        return;
    }

    TokenUsage total = project_usage();
    total.add(delta);

    std::error_code ec;
    std::filesystem::create_directories(project_.dir, ec);
    std::ofstream out(totals_file(), std::ios::trunc);
    if (!out) {
        return;  // a lost total is not worth interrupting the conversation for
    }
    out << json{
               {"project", project_.root.string()},
               {"usage", usage_to_json(total)},
           }
               .dump(1, '\t', false, nlohmann::json::error_handler_t::replace)
        << '\n';
}

TokenUsage SessionStore::project_usage() const {
    std::ifstream in(totals_file());
    if (!in) {
        return {};
    }
    const json document = json::parse(in, nullptr, /*allow_exceptions=*/false);
    if (!document.is_object()) {
        return {};
    }
    return usage_from_json(document.value("usage", json::object()));
}

}  // namespace crucible
