// SPDX-License-Identifier: MIT
//
// The engine's state, as an interface reads it.
//
// One function's worth of file, and kept apart from the methods because it is
// the one shape that crosses without being asked for: the window pushes it to
// the page every time the engine wakes it.
#include "methods.hpp"

#include <algorithm>
#include <mutex>
#include <unordered_set>

namespace crucible::api {
namespace {

// --- the vocabulary -------------------------------------------------------
//
// Enums cross the boundary as words, not numbers. A number is a thing the two
// sides have to agree about forever and cannot be read in a log; a word
// survives a reordering of the enum and says what it means when a request is
// printed out.

std::string_view mood_word(Mood mood) {
    switch (mood) {
        case Mood::Routing:  return "routing";
        case Mood::Loading:  return "loading";
        case Mood::Thinking: return "thinking";
        case Mood::Talking:  return "talking";
        case Mood::Error:    return "error";
        case Mood::Idle:     break;
    }
    return "idle";
}

std::string_view seat_word(SeatPhase phase) {
    switch (phase) {
        case SeatPhase::Missing:      return "missing";
        case SeatPhase::Dormant:      return "dormant";
        case SeatPhase::Loading:      return "loading";
        case SeatPhase::Active:       return "active";
        case SeatPhase::Unconfigured: break;
    }
    return "unconfigured";
}

json usage_json(const TokenUsage& usage) {
    return json{
        {"input_tokens",  usage.input_tokens},
        {"output_tokens", usage.output_tokens},
        {"turns",         usage.turns},
        {"output_ms",     usage.output_ms},
    };
}

/// Where a routing decision came from, as the transcript says it.
std::string_view route_source_word(RouteSource source) {
    switch (source) {
        case RouteSource::Model:    return "router model";
        case RouteSource::Keyword:  return "keywords";
        case RouteSource::Fallback: return "fallback";
        case RouteSource::Forced:   return "pinned";
    }
    return "fallback";
}

/// A turn's small parts: everything but what it said, what it thought, what
/// it did and what it was asked with. What a turn still arriving is sent
/// whole each time, beside what it adds to the rest (see PageTurns).
json turn_head(const Turn& turn) {
    json out{
        {"streaming",         turn.streaming},
        {"canceled",          turn.canceled},
        {"failed",            turn.failed},
        {"tokens_per_second", turn.tokens_per_second},
        {"prompt_tokens",     turn.prompt_tokens},
        {"output_tokens",     turn.output_tokens},
        {"load_ms",           turn.load_ms},
        {"rev",               turn.revision},
    };
    if (turn.interrupted) {
        out["interrupted"] = true;
    }
    if (turn.route) {
        // How the decision was reached, not just what it was. "the delegator
        // chose this, 100%" and "nothing chose it, this is the fallback" are
        // different claims and the screen should not make them look alike.
        out["route"] = json{
            {"expert",     turn.route->expert},
            {"confidence", turn.route->confidence},
            {"source",     route_source_word(turn.route->source)},
            {"detail",     turn.route->detail},
        };
    }
    return out;
}

/// The actions of a turn from the `from`th on.
json actions_json(const std::vector<TurnAction>& actions, std::size_t from = 0) {
    json out = json::array();
    for (std::size_t i = from; i < actions.size(); ++i) {
        const TurnAction& action = actions[i];
        json one{{"summary", action.summary}};
        if (!action.body.empty())     { one["body"]     = action.body; }
        if (!action.language.empty()) { one["language"] = action.language; }
        if (!action.picture.empty())  { one["picture"]  = action.picture; }
        if (action.thought_at != std::string::npos) { one["thought_at"] = action.thought_at; }
        out.push_back(std::move(one));
    }
    return out;
}

json turn_json(const Turn& turn) {
    json out = turn_head(turn);
    out["prompt"] = turn.prompt;
    out["reply"]  = turn.reply;
    // Reasoning is sent but kept apart from the reply, for the same reason the
    // window draws it apart: it is not the answer, and an interface that
    // concatenated them would make a reasoning model look broken.
    if (!turn.reasoning.empty()) {
        out["reasoning"] = turn.reasoning;
    }
    if (!turn.attachments.empty()) {
        out["attachments"] = attachments_json(turn.attachments);
    }
    if (!turn.actions.empty()) {
        out["actions"] = actions_json(turn.actions);
    }
    return out;
}

/// Whether `text` is at least `from` bytes long, and what it has after
/// those starts a whole character: what it adds is then text of its own.
bool goes_on_from(const std::string& text, std::size_t from) {
    return text.size() >= from
        && (text.size() == from || (static_cast<unsigned char>(text[from]) & 0xC0U) != 0x80U);
}

/// `now` as what it adds to `was`, a turn as the page was sent it: what it
/// has said and thought since, the actions it took since, and its small
/// parts whole. Null when `now` is not `was` gone further, which goes whole:
/// another turn in its place, or this one written over since (Turn::base).
json turn_grown(const PageTurns::Sent& was, const Turn& now) {
    if (now.base == 0 || now.base != was.base || now.actions.size() < was.actions
        || !goes_on_from(now.reply, was.reply) || !goes_on_from(now.reasoning, was.reasoning)) {
        return nullptr;
    }
    json out = turn_head(now);
    out["from"] = was.revision;
    if (now.reply.size() > was.reply) {
        out["reply_add"] = now.reply.substr(was.reply);
    }
    if (now.reasoning.size() > was.reasoning) {
        out["reasoning_add"] = now.reasoning.substr(was.reasoning);
    }
    if (now.actions.size() > was.actions) {
        out["actions_from"] = was.actions;
        out["actions"]      = actions_json(now.actions, was.actions);
    }
    return out;
}

}  // namespace

json attachments_json(const std::vector<attach::Tile>& attachments) {
    json out = json::array();
    for (const TurnAttachment& one : attachments) {
        out.push_back(json{{"path", one.path}, {"name", one.name}, {"label", one.label}, {"kind", one.kind}});
    }
    return out;
}

/// The whole drawable state.
///
/// Entire rather than a diff: what any caller asks for is the state as it is,
/// with nothing to agree about first. The window's own page is pushed this
/// thirty times a second while a reply streams (see Pusher in
/// gui/window.cpp), and is spared what it already holds: the turns it was
/// sent (PageTurns) and the large parts that have not changed (PageParts),
/// each of which it can put back from what it has.
json snapshot_to_json(const Snapshot& snapshot, bool with_turns) {
    // Which platform this is, for the words the page uses about it: where a
    // program it makes is found, what a shortcut is called.
#if defined(_WIN32)
    constexpr const char* platform = "windows";
#elif defined(__APPLE__)
    constexpr const char* platform = "macos";
#else
    constexpr const char* platform = "linux";
#endif
    json out{
        {"platform",         platform},
        {"mood",             mood_word(snapshot.mood)},
        {"status",           snapshot.status},
        {"status_since",     snapshot.status_since},
        {"busy",             snapshot.busy},
        {"delegator_ready",  snapshot.delegator_ready},
        {"context_used",     snapshot.context_used},
        {"context_size",     snapshot.context_size},
        {"tokens_per_second", snapshot.live_tokens_per_second},
        {"session_usage",    usage_json(snapshot.session_usage)},
        {"project_usage",    usage_json(snapshot.project_usage)},
        {"notices",          snapshot.notices},
    };

    // Present only while it is loading, so "is the delegator loading" and "how
    // far along" cannot disagree.
    if (!snapshot.delegator_problem.empty()) {
        out["delegator_problem"] = snapshot.delegator_problem;
    }
    if (snapshot.delegator_progress >= 0.0F) {
        out["delegator_progress"] = snapshot.delegator_progress;
    } else if (snapshot.delegator_unmeasured) {
        out["delegator_progress"] = -1;   // a spinner, loading with nothing to say how far
    }
    if (snapshot.resident) { out["resident"] = *snapshot.resident; }
    if (snapshot.linked)   { out["linked"]   = *snapshot.linked; }

    // What the turn is doing this moment, while it is doing something worth
    // watching apart from the reply. See Activity.
    if (const std::optional<Activity>& doing = snapshot.activity) {
        json one{{"kind", doing->kind}, {"label", doing->label}, {"since", doing->since}};
        if (!doing->detail.empty())   { one["detail"]   = doing->detail; }
        if (doing->progress >= 0.0F)  { one["progress"] = doing->progress; }
        if (doing->bytes > 0)         { one["bytes"]    = doing->bytes; }
        if (doing->lines > 0)         { one["lines"]    = doing->lines; }
        if (!doing->tail.empty())     { one["tail"]     = doing->tail; }
        if (!doing->language.empty()) { one["language"] = doing->language; }
        out["activity"] = std::move(one);
    }

    // What is in this machine's memory, for the foot of the right-hand panel.
    json local = json::array();
    for (const LocalModel& model : snapshot.local_models) {
        local.push_back(json{{"seat", model.seat}, {"file", model.file}, {"bytes", model.bytes},
                             {"delegator", model.delegator}});
    }
    out["local_models"] = std::move(local);

    // The roster and the seat states are parallel arrays in the engine and one
    // array of objects here. Two arrays that have to be zipped by index is a
    // thing every interface would have to get right separately.
    json experts = json::array();
    if (snapshot.roster) {
        const std::vector<Expert>& list = snapshot.roster->experts();
        for (std::size_t i = 0; i < list.size(); ++i) {
            const bool seated = i < snapshot.seats.size();
            json one{
                {"id",    list[i].id},
                {"name",  list[i].name},
                {"tag",   list[i].tag},
                {"blurb", list[i].blurb},
                {"phase", seat_word(seated ? snapshot.seats[i].phase
                                           : SeatPhase::Unconfigured)},
                {"progress", seated ? snapshot.seats[i].progress : 0.0F},
            };
            // Said only for the seats it is true of. A prompt routed to one
            // of these leaves the machine, and the panel marks it.
            if (seated && !snapshot.seats[i].provider.empty()) {
                one["provider"] = snapshot.seats[i].provider;
            }
            experts.push_back(std::move(one));
        }
    }
    out["experts"] = std::move(experts);

    if (with_turns) {
        json turns = json::array();
        for (const Turn& turn : snapshot.turns) {
            turns.push_back(turn_json(turn));
        }
        out["turns"] = std::move(turns);
    }

    if (snapshot.bench) {
        out["bench"] = *snapshot.bench;
    }
    if (snapshot.pending_edit) {
        // Both sides of the edit, because the interface draws them side by
        // side and asking for them in a second request would mean the file
        // could change between the two.
        out["pending_edit"] = json{
            {"path",   snapshot.pending_edit->path},
            {"before", snapshot.pending_edit->before},
            {"after",  snapshot.pending_edit->after},
        };
    }
    return out;
}

std::string PageTurns::turns_json(const TurnList& turns, bool grown) {
    const std::lock_guard<std::mutex> lock(mutex_);
    std::string out = "[";
    std::unordered_set<std::uint64_t> now;
    std::vector<Sent>                 placed;
    placed.reserve(grown ? turns.size() : 0);
    for (std::size_t i = 0; i < turns.size(); ++i) {
        const Turn& turn = turns[i];
        if (i > 0) {
            out += ',';
        }
        // A revision the page was sent is the same turn word for word, and
        // the page keeps every turn it was sent by revision: a stub names it.
        // A turn with none was made by hand, and goes whole. A turn that has
        // gone further since the page was sent it, the one still arriving,
        // goes as what it adds, where the page can take that.
        const Sent* was = grown && i < last_.size() ? &last_[i] : nullptr;
        json grew;
        if (turn.revision != 0 && sent_.count(turn.revision) != 0) {
            out += "{\"rev\":" + std::to_string(turn.revision) + ",\"stub\":true}";
        } else if (was != nullptr && turn.revision != 0 && sent_.count(was->revision) != 0
                   && !(grew = turn_grown(*was, turn)).is_null()) {
            out += grew.dump(-1, ' ', false, json::error_handler_t::replace);
        } else {
            out += turn_json(turn).dump(-1, ' ', false, json::error_handler_t::replace);
        }
        if (turn.revision != 0) {
            now.insert(turn.revision);
        }
        if (grown) {
            placed.push_back(Sent{turn.revision, turn.base, turn.reply.size(), turn.reasoning.size(),
                                  turn.actions.size()});
        }
    }
    out += ']';
    // What the page holds after this push: the turns of this transcript and
    // no others, so the set is as long as the conversation, not its history.
    sent_ = std::move(now);
    last_ = std::move(placed);
    return out;
}

void PageTurns::resend() {
    const std::lock_guard<std::mutex> lock(mutex_);
    sent_.clear();
    last_.clear();
}

json PageParts::keep(Snapshot& frame) {
    const std::lock_guard<std::mutex> lock(mutex_);
    json same = json::array();
    if (frame.pending_edit && frame.pending_edit == edit_) {
        frame.pending_edit.reset();
        same.push_back("pending_edit");
    } else {
        edit_ = frame.pending_edit;
    }
    if (frame.bench && frame.bench == bench_) {
        frame.bench.reset();
        same.push_back("bench");
    } else {
        bench_ = frame.bench;
    }
    return same;
}

std::string snapshot_json(const Snapshot& snapshot) {
    return snapshot_to_json(snapshot).dump(-1, ' ', false, json::error_handler_t::replace);
}

}  // namespace crucible::api
