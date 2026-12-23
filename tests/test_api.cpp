// SPDX-License-Identifier: MIT
//
// The JSON door.
//
// Every interface Crucible grows -- the window, the TypeScript one, the Python
// orchestrator -- reaches the engine through this and nothing else, so its
// shape is a contract rather than an implementation detail. What is worth
// pinning down without a running engine is all of that contract except the
// part that moves models: the reply always has the same shape, enums cross as
// words, and a mistake comes back as a sentence rather than a crash.
#include "runner_stand_in.hpp"
#include "test_helpers.hpp"

#include <ctime>
#include <fstream>
#include <thread>

#include <nlohmann/json.hpp>

#include "crucible/api/surface.hpp"
#include "crucible/config/config.hpp"
#include "crucible/lab/pyenv.hpp"
#include "crucible/lab/recipe.hpp"
#include "crucible/routing/expert.hpp"

using namespace crucible;
using json = nlohmann::json;

namespace {

/// A surface with nothing behind it.
///
/// Most of the contract is testable this way, and the half that is not --
/// does submit actually reach llama.cpp -- is not a unit test's business.
/// A surface standing on nothing: a host that owns no engine, no project and
/// no configuration, which is what every member of api::Host answers by
/// default.
api::Surface bare() {
    static api::Host nobody;
    return api::Surface(nobody);
}

json ask(api::Surface& surface, const std::string& request) {
    return json::parse(surface.handle(request), nullptr, false);
}

/// A host that keeps a configuration and takes every one it is given.
class RosterHost : public api::Host {
public:
    Config      config() const override { return config_; }
    std::string apply_config(Config config) override {
        config_ = std::move(config);
        return {};
    }
    Config config_;
};

/// The seat `id` on `host`'s roster.
const Expert& seat_of(const RosterHost& host, const std::string& id) {
    return host.config_.roster.at(*host.config_.roster.find(id));
}

}  // namespace

TEST(an_expert_is_edited_after_it_was_made_and_keeps_its_id) {
    RosterHost host;
    host.config_.roster = Roster::bare();
    std::string error;
    Expert math;
    math.name  = "Mathematics";
    math.blurb = "algebra and calculus";
    CHECK(host.config_.roster.add(math, error));
    Expert physics;
    physics.name  = "Physics";
    physics.blurb = "forces and fields";
    CHECK(host.config_.roster.add(physics, error));
    api::Surface surface(host);

    // Renamed, retagged and described again, under the id its chats are kept by.
    json reply = ask(surface, R"({"method":"expert.edit","params":{"id":"mathematics","name":"Math Tutor",)"
                              R"("tag":"mt","description":"proofs and geometry"}})");
    CHECK(reply["ok"] == true);
    CHECK_EQ(seat_of(host, "mathematics").id, ExpertId("mathematics"));
    CHECK_EQ(seat_of(host, "mathematics").name, std::string("Math Tutor"));
    CHECK_EQ(seat_of(host, "mathematics").tag, std::string("MT"));
    CHECK_EQ(seat_of(host, "mathematics").blurb, std::string("proofs and geometry"));
    // The keywords Crucible wrote follow the new description, and examples
    // for what the seat used to be for are gone.
    CHECK(seat_of(host, "mathematics").keywords == derive_keywords("Math Tutor", "proofs and geometry"));
    CHECK(seat_of(host, "mathematics").examples.empty());

    // Keywords and examples given are kept as given, without the empty ones.
    reply = ask(surface, R"({"method":"expert.edit","params":{"id":"mathematics",)"
                         R"("keywords":"proof, lemma ,","examples":"Prove it\n\nIs 7 prime?"}})");
    CHECK(reply["ok"] == true);
    CHECK(seat_of(host, "mathematics").keywords == std::vector<std::string>({"proof", "lemma"}));
    CHECK(seat_of(host, "mathematics").examples == std::vector<std::string>({"Prove it", "Is 7 prime?"}));
    // Chosen keywords stay through a new description; examples do not.
    reply = ask(surface, R"({"method":"expert.edit","params":{"id":"mathematics","description":"number theory"}})");
    CHECK(reply["ok"] == true);
    CHECK(seat_of(host, "mathematics").keywords == std::vector<std::string>({"proof", "lemma"}));
    CHECK(seat_of(host, "mathematics").examples.empty());

    // Refused, and nothing changed: a name or tag another seat answers to, a
    // tag too long, no description, and a seat that is not there.
    const std::string physics_tag = seat_of(host, "physics").tag;
    for (const std::string& refused : {
             std::string(R"({"method":"expert.edit","params":{"id":"mathematics","name":"physics"}})"),
             R"({"method":"expert.edit","params":{"id":"mathematics","tag":")" + physics_tag + R"("}})",
             std::string(R"({"method":"expert.edit","params":{"id":"mathematics","tag":"TOOLONG"}})"),
             std::string(R"({"method":"expert.edit","params":{"id":"mathematics","description":"  "}})"),
             std::string(R"({"method":"expert.edit","params":{"id":"nobody","name":"Someone"}})"),
         }) {
        CHECK(ask(surface, refused)["ok"] == false);
    }
    CHECK_EQ(seat_of(host, "mathematics").name, std::string("Math Tutor"));
    CHECK_EQ(seat_of(host, "mathematics").tag, std::string("MT"));
}

TEST(a_reply_always_has_the_same_shape_even_for_nonsense) {
    api::Surface surface = bare();

    // A caller that has to parse one format for success and another for
    // "your JSON was broken" will get the second one wrong, because it only
    // ever sees it by accident.
    for (const std::string broken : {"", "not json", "[1,2,3]", "\"a string\"", "{"}) {
        const json reply = ask(surface, broken);
        CHECK(reply.is_object());
        CHECK(reply.contains("ok"));
        CHECK(reply["ok"] == false);
        CHECK(reply.contains("error"));
        CHECK(!reply["error"].get<std::string>().empty());
    }
}

TEST(the_id_comes_back_whatever_it_was) {
    api::Surface surface = bare();
    // Numbers and strings both, because the caller picks and this has no
    // business having an opinion about which.
    CHECK(ask(surface, R"({"id":7,"method":"ping"})")["id"] == 7);
    CHECK(ask(surface, R"({"id":"abc","method":"ping"})")["id"] == "abc");
    // And a request with no id is answered rather than refused: fire and
    // forget is a reasonable thing for an interface to do.
    const json reply = ask(surface, R"({"method":"ping"})");
    CHECK(reply["ok"] == true);
    CHECK(reply["id"].is_null());
}

TEST(ping_answers_before_the_engine_exists) {
    // What a caller sends to find out whether anything is listening. If this
    // needed a running engine it could not answer the question it is for.
    api::Surface surface = bare();
    const json   reply   = ask(surface, R"({"id":1,"method":"ping"})");
    CHECK(reply["ok"] == true);
    CHECK(reply["result"]["version"] == std::string(CRUCIBLE_VERSION));
}

TEST(the_surface_lists_what_it_understands) {
    api::Surface surface = bare();
    const json   reply   = ask(surface, R"({"id":1,"method":"methods"})");
    CHECK(reply["ok"] == true);

    const auto listed = reply["result"].get<std::vector<std::string>>();
    CHECK(!listed.empty());
    CHECK(listed == api::Surface::methods());

    // Every method it advertises has to be one it actually answers. A list
    // that drifts from the implementation is worse than no list, because an
    // interface believes it. Asked in a data folder of its own: trainer.remove
    // takes no parameters, and asked here it took away the training
    // environment of whoever ran the suite. And with nobody to ask what is
    // newest: GitHub answers an address sixty times an hour.
    const TempDir        temp;
    const ScopedDataHome scoped(temp.path());
    const ScopedSetting  runners("CRUCIBLE_RUNNERS_URL", "file://" + (temp.path() / "nobody").generic_string());
    const ScopedSetting  llama("CRUCIBLE_RELEASES_URL", "file://" + (temp.path() / "nobody").generic_string());
    for (const std::string& method : listed) {
        const json one = ask(surface, json{{"id", 1}, {"method", method}}.dump());
        const std::string error = one.value("error", std::string{});
        CHECK(error.find("no method called") == std::string::npos);
    }
}

TEST(a_surface_with_no_window_does_not_start_another_crucible) {
    // The test above asks every method of a surface with nothing behind it,
    // and a restart there used to start the built Crucible -- a new window on
    // the desktop each time the suite ran, with no window here to close.
    api::Surface surface = bare();
    const json   reply   = ask(surface, R"({"id":1,"method":"self.restart"})");
    CHECK(reply["ok"] == false);
    CHECK(reply.value("error", std::string{}).find("cannot restart") != std::string::npos);
}

TEST(a_surface_with_no_window_does_not_update_itself) {
    api::Surface surface = bare();
    const json reply = ask(surface, R"({"id":1,"method":"update.install"})");
    CHECK(reply["ok"] == false);
    CHECK(reply.value("error", std::string{}).find("cannot update itself") != std::string::npos);
    CHECK(ask(surface, R"({"id":1,"method":"update.progress"})")["result"]["phase"] == "idle");
}

TEST(an_action_with_something_slow_in_it_leaves_that_for_another_thread) {
    // Deleting the training environment is tens of thousands of files. What
    // the window's thread does is decide; the rest is handed back to it, and
    // the answer with it.
    const TempDir        temp;
    const ScopedDataHome scoped(temp.path());
    const std::filesystem::path kept = lab::pyenv::root() / "venv" / "lib";
    std::filesystem::create_directories(kept);
    std::ofstream(kept / "torch.so") << "gigabytes";

    api::Surface        surface = bare();
    const api::Prepared asked   = surface.prepare(R"({"id":7,"method":"trainer.remove"})");
    CHECK(!asked.background);
    api::Surface::Started started = surface.start(asked);
    CHECK(started.text.empty());
    CHECK(static_cast<bool>(started.rest));
    CHECK(std::filesystem::exists(kept / "torch.so"));

    std::string answer;
    std::thread([&] { answer = started.rest(); }).join();
    const json reply = json::parse(answer, nullptr, false);
    CHECK_EQ(reply["id"].get<int>(), 7);
    CHECK(reply["ok"] == true);
    CHECK(reply["result"]["removed"] == true);
    CHECK(!std::filesystem::exists(lab::pyenv::root()));

    // Asked in one piece, it is done in one piece; and an action with nothing
    // slow in it has nothing left over.
    CHECK(ask(surface, R"({"id":8,"method":"trainer.remove"})")["ok"] == true);
    started = surface.start(surface.prepare(R"({"id":9,"method":"runtime.progress"})"));
    CHECK(!started.text.empty());
    CHECK(!started.rest);

    // What waits on the network is a lookup, which never has the window's
    // thread at all.
    for (const char* const method : {"llama.check", "mlx.check", "runners.check", "llama.remove", "shelf.archive"}) {
        CHECK(surface.prepare(json{{"id", 1}, {"method", method}}.dump()).background);
    }
}

TEST(which_runtime_runs_what_is_chosen_through_the_api) {
    const TempDir        temp;
    const ScopedDataHome scoped(temp.path() / "data");
    const ScopedSetting  nobody("CRUCIBLE_RUNNERS_URL", "file://" + (temp.path() / "nobody").generic_string());
    RosterHost           host;
    host.config_.models_dir = (temp.path() / "models").string();
    std::string error;
    Expert      seat;
    seat.id = "writing", seat.name = "Writing", seat.blurb = "stories, letters, essays";
    CHECK(host.config_.roster.add(std::move(seat), error));
    std::filesystem::create_directories(temp.path() / "models" / "folder");
    std::ofstream(temp.path() / "models" / "a.gguf", std::ios::binary) << "GGUF";
    std::ofstream(temp.path() / "models" / "folder" / "config.json") << "{}";
    std::ofstream(temp.path() / "models" / "folder" / "model.safetensors", std::ios::binary)
        << std::string("\x02\0\0\0\0\0\0\0{}", 10);
    host.config_.experts["writing"].path = (temp.path() / "models" / "a.gguf").string();

    api::Surface surface(host);
    const auto   call = [&surface](const char* method, json params) {
        return ask(surface, json{{"id", 1}, {"method", method}, {"params", std::move(params)}}.dump());
    };
    const auto row = [&call](const char* id) {
        const json listed = call("runners.list", {});
        for (const json& one : listed["result"]["runners"]) {
            if (one["id"] == id) {
                return one;
            }
        }
        return json{};
    };
    const auto refused = [&call](const char* method, json params) {
        const json reply = call(method, std::move(params));
        CHECK(reply["ok"] == false);
        return reply.value("error", std::string());
    };

    // Before there is one: llama.cpp runs its own, and a folder nothing.
    json here = call("models", {})["result"];
    CHECK_EQ(here["models"].size(), std::size_t{2});
    CHECK_EQ(here["runtimes"].size(), std::size_t{1});
    CHECK(here["runtimes"][0] == json({{"id", "llama.cpp"}, {"name", "llama.cpp"}, {"formats", {"gguf"}}}));
    CHECK(!here["cannot"].contains("gguf"));
    CHECK(here["cannot"]["safetensors"].get<std::string>().find("Settings, Runtimes") != std::string::npos);
    CHECK(row("llama.cpp")["runs"] == json({"gguf"}));
    CHECK(row("llama.cpp")["built_in"] == true);
    CHECK_EQ(row("smallm")["installed"].get<std::string>(), std::string());
    CHECK_EQ(refused("runners.use", {{"format", "gguf"}, {"id", "smallm"}}), std::string("SmaLLM is not installed"));
    CHECK(refused("runners.remove", {{"id", "smallm"}}).find("smallm") != std::string::npos);

    // With one, a format runs on it, and an expert may still have its own.
    bring_stand_in("0.8.3");
    here = call("models", {})["result"];
    CHECK_EQ(here["runtimes"].size(), std::size_t{2});
    CHECK(here["runtimes"][1]["id"] == "smallm");
    CHECK_EQ(row("smallm")["installed"].get<std::string>(), std::string("0.8.3"));
    CHECK(call("runners.use", {{"format", "gguf"}, {"id", "smallm"}})["ok"] == true);
    CHECK_EQ(host.config_.runtimes["gguf"], std::string("smallm"));
    CHECK(row("smallm")["runs"] == json({"gguf"}));
    CHECK(row("llama.cpp")["runs"] == json::array());
    CHECK(call("expert.runtime", {{"id", "writing"}, {"runtime", "llama.cpp"}})["ok"] == true);
    CHECK_EQ(host.config_.experts["writing"].runtime, std::string("llama.cpp"));
    CHECK(call("expert.runtime", {{"id", "writing"}, {"runtime", ""}})["ok"] == true);
    CHECK_EQ(host.config_.experts["writing"].runtime, std::string());
    CHECK(call("runners.use", {{"format", "gguf"}, {"id", ""}})["ok"] == true);
    CHECK(host.config_.runtimes.empty());
    CHECK(row("llama.cpp")["runs"] == json({"gguf"}));

    // What makes no sense is refused in words.
    CHECK_EQ(refused("runners.use", {{"format", "png"}, {"id", "smallm"}}), std::string("no such format: \"png\""));
    CHECK_EQ(refused("runners.use", {{"format", "safetensors"}, {"id", "smallm"}}),
             std::string("\"smallm\" does not run Safetensors models"));
    CHECK_EQ(refused("expert.runtime", {{"id", "nobody"}, {"runtime", "smallm"}}),
             std::string("there is no expert called \"nobody\""));
    CHECK_EQ(refused("expert.runtime", {{"id", "writing"}, {"runtime", "vllm"}}),
             std::string("vLLM does not run GGUF models"));
    CHECK_EQ(refused("expert.runtime", {{"id", "writing"}, {"runtime", "nothing"}}),
             std::string("there is no runtime called \"nothing\""));
    host.config_.experts["writing"].path = (temp.path() / "models" / "folder").string();
    CHECK_EQ(refused("expert.runtime", {{"id", "writing"}, {"runtime", "smallm"}}),
             std::string("SmaLLM does not run Safetensors models"));

    // Asked what is newest with nobody there to say, what is here stays, and
    // the row says why there is no answer.
    const json checked = call("runners.check", {{"ids", {"smallm"}}});
    CHECK(checked["ok"] == true);
    CHECK_EQ(row("smallm")["installed"].get<std::string>(), std::string("0.8.3"));
    CHECK(!row("smallm")["error"].get<std::string>().empty());
    CHECK(call("runners.remove", {{"id", "smallm"}})["ok"] == true);
    CHECK_EQ(row("smallm")["installed"].get<std::string>(), std::string());
}

TEST(a_model_says_which_runtimes_do_not_read_it_and_a_format_what_it_takes) {
    const TempDir        temp;
    const ScopedDataHome scoped(temp.path() / "data");
    const ScopedSetting  nobody("CRUCIBLE_RUNNERS_URL", "file://" + (temp.path() / "nobody").generic_string());
    RosterHost           host;
    host.config_.models_dir = (temp.path() / "models").string();
    std::string error;
    Expert      seat;
    seat.id = "writing", seat.name = "Writing", seat.blurb = "stories, letters, essays";
    CHECK(host.config_.roster.add(std::move(seat), error));
    for (const char* name : {"plain", "awq"}) {
        const std::filesystem::path folder = temp.path() / "models" / name;
        std::filesystem::create_directories(folder);
        std::ofstream(folder / "config.json")
            << (std::string(name) == "awq" ? R"({"quantization_config": {"quant_method": "awq", "bits": 4}})" : "{}");
        std::ofstream(folder / "model.safetensors", std::ios::binary) << std::string("\x02\0\0\0\0\0\0\0{}", 10);
    }
    api::Surface surface(host);
    const auto   call = [&surface](const char* method, json params) {
        return ask(surface, json{{"id", 1}, {"method", method}, {"params", std::move(params)}}.dump());
    };
    const auto named = [](const json& list, const char* key, const std::string& name) {
        for (const json& one : list) {
            if (one[key] == name) {
                return one;
            }
        }
        return json{};
    };

    // What there is to search in, and what each takes that nothing runs yet.
    json formats = call("market.formats", {})["result"]["formats"];
    CHECK_EQ(formats.size(), std::size_t{6});
    CHECK(named(formats, "id", "gguf") == json({{"id", "gguf"}, {"name", "GGUF"}, {"lacks", ""}, {"installable", false}}));
    CHECK_EQ(named(formats, "id", "safetensors")["lacks"].get<std::string>(), std::string("Needs a runtime"));
    CHECK(named(formats, "id", "safetensors")["installable"] == true);
    CHECK(!named(formats, "id", "exl3")["lacks"].get<std::string>().empty());
    // Where one alone would do, it is named.
    CHECK_EQ(named(formats, "id", "litert")["lacks"].get<std::string>(), std::string("Needs LiteRT-LM"));
    CHECK(named(formats, "id", "litert")["installable"] == true);

    // One runtime reads the plain one, and says it does not read the other,
    // which takes another, by name.
    bring_stand_in("5.27.1", false, "transformers");
    CHECK(named(call("market.formats", {})["result"]["formats"], "id", "safetensors")["lacks"] == "");
    const json here = call("models", {})["result"];
    CHECK(!here["cannot"].contains("safetensors"));
    CHECK(!named(here["models"], "name", "plain").contains("refused"));
    CHECK(!named(here["models"], "name", "plain").contains("cannot"));
    const json awq = named(here["models"], "name", "awq");
    CHECK(awq["refused"] == json({"mistralrs", "transformers", "max"}));
    const std::string why = awq["cannot"].get<std::string>();
    CHECK(why.rfind("Needs ", 0) == 0 || why == "Nothing here runs AWQ models");
    host.config_.experts["writing"].path = (temp.path() / "models" / "awq").string();
    json reply = call("expert.runtime", {{"id", "writing"}, {"runtime", "transformers"}});
    CHECK(reply["ok"] == false);
    CHECK_EQ(reply.value("error", std::string()), std::string("Transformers does not run AWQ models"));
    host.config_.experts["writing"].path = (temp.path() / "models" / "plain").string();
    CHECK(call("expert.runtime", {{"id", "writing"}, {"runtime", "transformers"}})["ok"] == true);
}

TEST(an_unknown_method_names_itself_in_the_refusal) {
    api::Surface surface = bare();
    const json   reply   = ask(surface, R"({"id":1,"method":"summon"})");
    CHECK(reply["ok"] == false);
    // The name is in the message because the caller's bug is almost always a
    // typo, and a bare "unknown method" makes them go and find which one.
    CHECK(reply["error"].get<std::string>().find("summon") != std::string::npos);
}

TEST(a_request_with_no_method_says_so) {
    api::Surface surface = bare();
    const json   reply   = ask(surface, R"({"id":1,"params":{}})");
    CHECK(reply["ok"] == false);
}

TEST(everything_that_moves_a_model_refuses_without_an_engine) {
    api::Surface surface = bare();
    for (const std::string method : {"snapshot", "submit", "cancel", "release", "edit.approve"}) {
        const json reply = ask(surface, json{{"id", 1}, {"method", method}}.dump());
        CHECK(reply["ok"] == false);
    }
}

TEST(there_is_no_build_to_start_stop_or_list) {
    // Every prompt is worked in one loop: a build was a mode of its own, with
    // its methods, and they are gone rather than kept as doors to nothing.
    api::Surface surface = bare();
    for (const std::string method : {"cook.start", "cook.stop", "cook.cancel", "cook.answer", "build.start",
                                     "history.cook", "teach.list"}) {
        const json reply = ask(surface, json{{"id", 1}, {"method", method}}.dump());
        CHECK(reply["ok"] == false);
        CHECK(reply.value("error", std::string()).find("no method called") != std::string::npos);
    }
}

TEST(a_snapshot_crosses_as_words_rather_than_numbers) {
    // An enum sent as an integer is a thing both sides have to agree about
    // forever, cannot be read in a log, and silently changes meaning when
    // somebody reorders the enum.
    Snapshot snapshot;
    snapshot.mood   = Mood::Talking;
    snapshot.status = "answering";
    snapshot.busy   = true;

    const json out = json::parse(api::snapshot_json(snapshot));
    CHECK(out["mood"] == "talking");
    CHECK(out["status"] == "answering");
    CHECK(out["busy"] == true);
    // Absent things are absent rather than null or empty-string sentinels.
    CHECK(!out.contains("resident"));
    CHECK(!out.contains("linked"));
    CHECK(out["experts"].is_array());
    CHECK(out["turns"].is_array());
}

TEST(a_turn_keeps_its_reasoning_apart_from_its_answer) {
    // Concatenating them is what made gpt-oss look broken in the window, and
    // an interface that received one field could not do anything else.
    Snapshot snapshot;
    Turn     turn;
    turn.prompt    = "why";
    turn.reply     = "because";
    turn.reasoning = "let me think";
    snapshot.turns.push_back(turn);

    const json out = json::parse(api::snapshot_json(snapshot))["turns"][0];
    CHECK(out["prompt"] == "why");
    CHECK(out["reply"] == "because");
    CHECK(out["reasoning"] == "let me think");

    // And a turn that did no thinking carries no empty field for it.
    Snapshot plain;
    Turn     quiet;
    quiet.reply = "yes";
    plain.turns.push_back(quiet);
    CHECK(!json::parse(api::snapshot_json(plain))["turns"][0].contains("reasoning"));
}

TEST(the_roster_and_its_seats_arrive_zipped) {
    // They are parallel arrays in the engine. Sending them that way would
    // make every interface zip them by index separately, and one of them
    // would eventually do it wrong on a roster that had just changed.
    auto roster  = std::make_shared<Roster>(Roster::bare());
    Expert expert;
    expert.name  = "Mathematics";
    expert.blurb = "algebra, calculus, proofs";   // a seat with no blurb is refused
    std::string error;
    CHECK(roster->add(expert, error));

    Snapshot snapshot;
    snapshot.roster = roster;
    snapshot.seats  = {SeatState{SeatPhase::Active, 0.5F, {}}};

    const json out = json::parse(api::snapshot_json(snapshot))["experts"][0];
    CHECK(out["name"] == "Mathematics");
    CHECK(out["phase"] == "active");
    CHECK(out["progress"] == 0.5F);
}

TEST(a_roster_longer_than_its_seat_list_does_not_read_off_the_end) {
    // The two are published together and should always match, but "should"
    // is doing a lot of work across a thread boundary, and the cost of being
    // wrong here is a read past the end of a vector.
    auto roster = std::make_shared<Roster>(Roster::bare());
    for (const char* name : {"Mathematics", "Physics"}) {
        Expert expert;
        expert.name  = name;
        expert.blurb = "what it is for";
        std::string error;
        CHECK(roster->add(expert, error));
    }

    Snapshot snapshot;
    snapshot.roster = roster;   // and no seats at all
    const json out  = json::parse(api::snapshot_json(snapshot));
    CHECK(out["experts"].size() == 2);
    CHECK(out["experts"][1]["phase"] == "unconfigured");
}

TEST(a_pending_edit_carries_both_sides_at_once) {
    // The interface draws them side by side. Fetching the second half in a
    // second request would let the file change between the two.
    Snapshot snapshot;
    auto     edit  = std::make_shared<PendingEdit>();
    edit->path     = "src/calc.py";
    edit->before   = "old";
    edit->after    = "new";
    snapshot.pending_edit = edit;

    const json out = json::parse(api::snapshot_json(snapshot))["pending_edit"];
    CHECK(out["path"] == "src/calc.py");
    CHECK(out["before"] == "old");
    CHECK(out["after"] == "new");
}

// ---------------------------------------------------------------------------
// The two long installs
//
// Compiling a runtime and building the trainer's Python are the two things an
// interface can start that take minutes. Both are optional -- a Surface built
// without them is what a test harness or a headless caller has -- so the
// method has to say so rather than crash, and it has to say so differently
// from "no such method".
// ---------------------------------------------------------------------------

TEST(the_installs_are_methods_whether_or_not_this_build_can_run_them) {
    api::Surface surface = bare();
    const json   listed  = ask(surface, R"({"method":"methods"})")["result"];

    for (const char* name : {"runtime.build", "runtime.cancel", "runtime.dismiss",
                             "runtime.progress", "trainer.install", "trainer.cancel",
                             "trainer.dismiss", "trainer.flavors"}) {
        bool found = false;
        for (const auto& entry : listed) {
            found = found || entry == name;
        }
        CHECK(found);
        if (!found) {
            std::printf("      %s is not in methods()\n", name);
        }
    }
}

TEST(a_surface_with_no_installer_says_so_rather_than_crashing) {
    api::Surface surface = bare();

    // The distinction that matters: "this build cannot" is a fact about the
    // caller's Surface, and "no such method" would send them looking for a
    // typo that is not there.
    for (const char* request : {R"({"method":"runtime.build","params":{"backend":"cuda"}})",
                                R"({"method":"runtime.cancel"})",
                                R"({"method":"runtime.dismiss"})",
                                R"({"method":"trainer.install"})",
                                R"({"method":"trainer.cancel"})",
                                R"({"method":"trainer.dismiss"})"}) {
        const json reply = ask(surface, request);
        CHECK(reply["ok"] == false);
        CHECK(reply["error"].get<std::string>().find("cannot") != std::string::npos);
    }
}

TEST(progress_is_readable_before_anything_has_started) {
    // The page asks for this on the way into the settings screen, before any
    // build exists. An error there would be an error on a screen that is
    // merely being opened.
    api::Surface surface = bare();
    const json   reply   = ask(surface, R"({"method":"runtime.progress"})");
    CHECK(reply["ok"] == true);
    CHECK(reply["result"]["running"] == false);
    CHECK(reply["result"]["phase"] == "idle");
}

TEST(the_flavors_say_what_installing_would_cost) {
    // Somebody on a metered connection is entitled to know before it starts
    // rather than after, so the sizes are part of the offer and not a
    // footnote on the progress bar.
    api::Surface surface = bare();
    const json   out     = ask(surface, R"({"method":"trainer.flavors"})")["result"];

    CHECK(out.size() == 3);
    int suggested = 0;
    for (const auto& flavor : out) {
        CHECK(!flavor["id"].get<std::string>().empty());
        CHECK(!flavor["note"].get<std::string>().empty());
        CHECK(flavor["download"].get<std::uint64_t>() > 0);
        CHECK(flavor["installed"].get<std::uint64_t>() > 0);
        // What it unpacks to is larger than what comes down the wire. A
        // figure the other way round would be a wrong promise about disk.
        CHECK(flavor["installed"].get<std::uint64_t>()
              >= flavor["download"].get<std::uint64_t>());
        suggested += flavor["suggested"].get<bool>() ? 1 : 0;
    }
    // Exactly one, so the screen can mark it without choosing between two.
    CHECK(suggested == 1);
}

TEST(a_backend_that_does_not_exist_is_refused_by_name) {
    api::Surface surface = bare();
    const json   reply   = ask(surface, R"({"method":"runtime.build","params":{"backend":"xyz"}})");
    CHECK(reply["ok"] == false);
    // Not "this build cannot compile runtimes": the backend is the problem,
    // and saying the other thing sends them to check their build options.
    CHECK(reply["error"].get<std::string>().find("backend") != std::string::npos);
}

TEST(a_bench_result_is_posted_without_what_stays_on_this_machine) {
    const TempDir        temp;
    const ScopedDataHome scoped(temp.path());
    const std::filesystem::path bench   = temp.path() / "crucible" / "bench";
    const std::filesystem::path results = bench / "results";
    std::filesystem::create_directories(results);
    // A result as the runner keeps it: the board's fields, the names that are
    // free text and stay here, and then what is this machine's -- where the
    // model is, every answer, the worked scores.
    const json kept{
        {"schema", 1}, {"suite", "crucible-bench-1"}, {"size", "quick"}, {"crucible", "0.9.5"},
        {"llama", "b11846"}, {"date", "2026-10-26"},
        {"model", {{"file", "tiny.gguf"}, {"sha256", std::string(64, 'a')}, {"bytes", 1000}, {"name", "Tiny"},
                   {"arch", "llama"}, {"params", 1000000}, {"quant", "Q4_K_M"}}},
        {"settings", {{"context", 20480}, {"max_tokens", 16384}, {"temperature", 0}, {"effort", "default"}}},
        {"hardware", {{"backend", "CUDA"}, {"gpus", json::array({"A card"})}, {"gpu_count", 1}, {"memory_gb", 12.0}}},
        {"benchmarks", {{"gsm8k", {{"n", 50}, {"correct", 40}}}}},
        {"speed", {{"gen_tps", 100.5}}}, {"seconds", 90},
        {"id", "run-0"}, {"path", "/home/someone/models/tiny.gguf"}, {"stopped", false},
        {"skills", {{"math", 0.8}}}, {"overall", 0.8},
        {"items", {{"gsm8k", json::array({json{{"i", 1}, {"ok", true}, {"answer", "#### 4"}}})}}}};
    std::ofstream(results / "run-0.json") << kept.dump();
    // Where Hugging Face has the file, found before and kept by its hash, so
    // nothing here asks the network: under the name it has there.
    std::ofstream(bench / "public.json")
        << json{{std::string(64, 'a'), {{"repo", "someone/tiny-GGUF"}, {"file", "tiny-Q4_K_M.gguf"}}}}.dump();

    api::Surface surface = bare();
    const json reply = ask(surface, R"({"id":1,"method":"bench.posting","params":{"id":"run-0"}})");
    CHECK(reply["ok"] == true);
    CHECK(reply["result"]["public"] == true);
    CHECK(!reply["result"].contains("offline"));
    const json posting = reply["result"]["posting"];
    for (const char* mine : {"id", "path", "stopped", "skills", "overall", "items"}) {
        CHECK(!posting.contains(mine));
    }
    // The board's format exactly: no model name, no card names, and the file
    // as Hugging Face has it.
    CHECK((posting["model"] == json{{"file", "tiny-Q4_K_M.gguf"}, {"sha256", std::string(64, 'a')}, {"bytes", 1000},
                                     {"repo", "someone/tiny-GGUF"}, {"arch", "llama"}, {"params", 1000000},
                                     {"quant", "Q4_K_M"}}));
    CHECK((posting["hardware"] == json{{"backend", "CUDA"}, {"gpu_count", 1}, {"memory_gb", 12.0}}));
    CHECK((posting["benchmarks"] == json{{"gsm8k", {{"n", 50}, {"correct", 40}}}}));
    CHECK(reply["result"]["repo"] == "mattsaund/crucible-bench");

    // An id that could be a path is no result.
    CHECK(ask(surface, R"({"id":2,"method":"bench.posting","params":{"id":"../../config"}})")["ok"] == false);
    // The list leaves out every answer; the one result opened has them.
    const json list = ask(surface, R"({"id":3,"method":"bench.results"})");
    CHECK(list["result"]["results"].size() == 1);
    CHECK(!list["result"]["results"][0].contains("items"));
    CHECK(ask(surface, R"({"id":4,"method":"bench.result","params":{"id":"run-0"}})")["result"].contains("items"));
    CHECK(ask(surface, R"({"id":5,"method":"bench.delete","params":{"id":"run-0"}})")["ok"] == true);
    CHECK(!std::filesystem::exists(results / "run-0.json"));
}

TEST(a_bench_result_posts_only_names_of_the_boards_form) {
    const TempDir        temp;
    const ScopedDataHome scoped(temp.path());
    const std::filesystem::path results = temp.path() / "crucible" / "bench" / "results";
    std::filesystem::create_directories(results);
    // Names the board would turn away, card names from before results kept a
    // count, and no hash: nothing to look for on Hugging Face, so no network.
    const json kept{
        {"schema", 1}, {"suite", "crucible-bench-1"}, {"size", "quick"}, {"crucible", "0.9.5"},
        {"llama", "b11846"}, {"date", "2026-10-26"},
        {"model", {{"file", "my model.gguf"}, {"bytes", 1000}, {"name", "Mine"}, {"arch", "Llama 3"},
                   {"quant", "q4 k m"}}},
        {"settings", {{"context", 20480}, {"max_tokens", 16384}, {"temperature", 0}, {"effort", "default"}}},
        {"hardware", {{"backend", "MUSA"}, {"gpus", json::array({"One", "Two"})}, {"memory_gb", -1}}},
        {"benchmarks", {{"gsm8k", {{"n", 50}, {"correct", 40}}}}},
        {"id", "run-1"}};
    std::ofstream(results / "run-1.json") << kept.dump();

    api::Surface surface = bare();
    const json reply = ask(surface, R"({"id":1,"method":"bench.posting","params":{"id":"run-1"}})");
    CHECK(reply["ok"] == true);
    CHECK(reply["result"]["public"] == false);
    const json posting = reply["result"]["posting"];
    CHECK((posting["model"] == json{{"file", "my model.gguf"}, {"bytes", 1000}}));
    CHECK((posting["hardware"] == json{{"gpu_count", 2}}));
    // And it does not go.
    CHECK(ask(surface, R"({"id":2,"method":"bench.post","params":{"id":"run-1"}})")["ok"] == false);
}

TEST(a_bench_result_of_a_model_made_here_says_so_and_is_not_offered_to_the_board) {
    const TempDir        temp;
    const ScopedDataHome scoped(temp.path());
    const std::filesystem::path results = temp.path() / "crucible" / "bench" / "results";
    std::filesystem::create_directories(results);
    // A fine-tune the lab made, in the models folder.
    const std::filesystem::path made = temp.path() / "models" / "kitchen-Q4_K_M.gguf";
    std::filesystem::create_directories(made.parent_path());
    std::ofstream(made) << "GGUF";
    lab::Recipe recipe;
    recipe.name         = "Kitchen";
    recipe.id           = "kitchen";
    recipe.trained_path = made.string();
    recipe.stage        = lab::Stage::Finished;
    std::string error;
    CHECK(lab::save(recipe, error));
    // Its result, with a fingerprint Hugging Face would be asked about if
    // anything asked; and a result of some other file.
    const auto result = [](const std::string& id, const std::string& path) {
        return json{{"schema", 1}, {"suite", "crucible-bench-1"}, {"size", "quick"}, {"crucible", "0.9.5"},
                    {"llama", "b11846"}, {"date", "2026-10-26"},
                    {"model", {{"file", std::filesystem::path(path).filename().string()}, {"sha256", std::string(64, 'c')},
                               {"bytes", 4}}},
                    {"settings", {{"context", 20480}, {"max_tokens", 16384}, {"temperature", 0}, {"effort", "default"}}},
                    {"benchmarks", {{"gsm8k", {{"n", 50}, {"correct", 40}}}}},
                    {"id", id}, {"path", path}};
    };
    std::ofstream(results / "made-0.json") << result("made-0", made.string()).dump();
    std::ofstream(results / "other-0.json") << result("other-0", (temp.path() / "models" / "other.gguf").string()).dump();

    api::Surface surface = bare();
    const json list = ask(surface, R"({"id":1,"method":"bench.results"})")["result"]["results"];
    CHECK(list.size() == 2);
    for (const json& one : list) {
        CHECK(one.value("made", std::string()) == (one["id"] == "made-0" ? "fine-tune" : ""));
    }
    CHECK(ask(surface, R"({"id":2,"method":"bench.result","params":{"id":"made-0"}})")["result"]["made"] == "fine-tune");
    // Nobody is asked where it is public: it is not, and the dialog says why.
    const json posting = ask(surface, R"({"id":3,"method":"bench.posting","params":{"id":"made-0"}})");
    CHECK(posting["ok"] == true);
    CHECK(posting["result"]["public"] == false);
    CHECK(posting["result"]["made"] == "fine-tune");
    CHECK(!posting["result"]["posting"]["model"].contains("repo"));
    const json post = ask(surface, R"({"id":4,"method":"bench.post","params":{"id":"made-0"}})");
    CHECK(post["ok"] == false);
    CHECK(post["error"].get<std::string>().find("fine-tune") != std::string::npos);
}

TEST(the_page_is_sent_a_turn_it_already_has_as_a_stub) {
    Snapshot snapshot;
    Turn finished;
    finished.prompt = "is 7 prime?";
    finished.reply  = "Yes.";
    finished.revision = 11;
    Turn streaming;
    streaming.prompt = "and 9?";
    streaming.reply  = "No";
    streaming.streaming = true;
    streaming.revision = 12;
    snapshot.turns.push_back(finished);
    snapshot.turns.push_back(streaming);

    api::PageTurns page;
    const json first = json::parse(page.turns_json(snapshot.turns));
    CHECK(first[0]["reply"] == "Yes.");
    CHECK(first[1]["rev"] == 12);

    // The same turns again: both stubs. One changed: that one whole.
    const json again = json::parse(page.turns_json(snapshot.turns));
    CHECK(again[0]["stub"] == true);
    CHECK(again[0]["rev"] == 11);
    CHECK(!again[0].contains("reply"));
    Snapshot later;
    later.turns.push_back(finished);
    streaming.reply = "No: 3 x 3.";
    streaming.revision = 13;
    later.turns.push_back(streaming);
    const json next = json::parse(page.turns_json(later.turns));
    CHECK(next[0]["stub"] == true);
    CHECK(next[1]["reply"] == "No: 3 x 3.");

    // A turn made by hand has no revision, and is always sent whole.
    Snapshot hand;
    Turn plain;
    plain.prompt = "hi";
    hand.turns.push_back(plain);
    page.turns_json(hand.turns);
    CHECK(json::parse(page.turns_json(hand.turns))[0]["prompt"] == "hi");
}

TEST(the_window_is_sent_a_reply_still_arriving_as_what_it_adds) {
    Turn streaming;
    streaming.prompt    = "write it";
    streaming.reply     = "Here is";
    streaming.reasoning = "Plan: a page";
    streaming.streaming = true;
    streaming.revision  = 21;
    streaming.base      = 21;
    TurnAction wrote;
    wrote.summary  = "wrote index.html  +40 -0";
    wrote.body     = std::string(5000, 'x');
    wrote.language = "index.html";
    streaming.actions.push_back(wrote);
    const auto frame = [](const Turn& turn) {
        Snapshot one;
        one.turns.push_back(turn);
        return one;
    };

    api::PageTurns page;
    CHECK(json::parse(page.turns_json(frame(streaming).turns, true))[0]["reply"] == "Here is");
    // Gone further: only what it adds, and its small parts, none of the file.
    streaming.reply += " the page: caf\xc3\xa9";
    streaming.reasoning += ", then check it";
    streaming.output_tokens = 9;
    streaming.revision = 22;
    const std::string text = page.turns_json(frame(streaming).turns, true);
    const json        grew = json::parse(text)[0];
    CHECK(grew["from"] == 21);
    CHECK(grew["rev"] == 22);
    CHECK(grew["reply_add"] == " the page: caf\xc3\xa9");
    CHECK(grew["reasoning_add"] == ", then check it");
    CHECK(grew["output_tokens"] == 9);
    CHECK(!grew.contains("reply") && !grew.contains("prompt") && !grew.contains("actions"));
    CHECK(text.size() < 1000);
    // An action taken since: those from where they differ.
    TurnAction ran;
    ran.summary = "ran ls";
    streaming.actions.push_back(ran);
    streaming.revision = 23;
    const json acted = json::parse(page.turns_json(frame(streaming).turns, true))[0];
    CHECK(acted["actions_from"] == 1);
    CHECK(acted["actions"].size() == 1 && acted["actions"][0]["summary"] == "ran ls");
    // Written over rather than gone further, it goes whole, longer than it
    // was or not; and to a page that cannot put one together, always whole.
    streaming.reply    = "Here is the page: caf\xc3\xa9, written over";
    streaming.revision = 24;
    streaming.base     = 24;
    CHECK(json::parse(page.turns_json(frame(streaming).turns, true))[0]["reply"]
          == "Here is the page: caf\xc3\xa9, written over");
    streaming.reply += " again";
    streaming.revision = 25;
    CHECK(json::parse(page.turns_json(frame(streaming).turns, false))[0]["reply"]
          == "Here is the page: caf\xc3\xa9, written over again");
    // Another turn in its place, or one made by hand, goes whole too.
    Turn other = streaming;
    other.reply    = "Here is the page: caf\xc3\xa9, written over again, and more";
    other.revision = 26;
    other.base     = 26;
    CHECK(json::parse(page.turns_json(frame(other).turns, true))[0].contains("prompt"));
    other.reply += ".";
    other.revision = 27;
    other.base     = 0;
    CHECK(json::parse(page.turns_json(frame(other).turns, true))[0].contains("prompt"));
}

namespace {

/// A host with a state and nothing else: what the window's page is pushed.
class StateHost : public api::Host {
public:
    AppState* state() override { return &state_; }
    AppState  state_;

    /// And who a turn was asked again of.
    bool retry_turn(std::size_t, std::optional<ExpertId> expert) override {
        asked_ = expert.value_or("the delegator");
        return true;
    }
    std::string asked_;
};

}  // namespace

TEST(a_prompt_asked_again_goes_to_the_expert_it_was_for) {
    // Asking again always went to the delegator, so an answer from an expert
    // chosen by name came back from another.
    StateHost   host;
    Config      config;
    std::string error;
    config.roster = Roster::bare();
    for (const char* const name : {"Physics", "Writing", "Empty"}) {
        Expert seat;
        seat.name  = name;
        seat.blurb = "what it is for";
        CHECK(config.roster.add(seat, error));
    }
    config.experts["physics"].model = "physics.gguf";
    config.experts["writing"].model = "writing.gguf";
    host.state_.configure_seats(config);
    // Sent by name, chosen by the delegator, not routed at all, and by name
    // to a seat that has no model now and to one that is gone.
    const auto sent = [&](const char* expert, RouteSource source) {
        const std::size_t at = host.state_.begin_turn("is 7 prime?", {});
        host.state_.set_route(at, RouteDecision{expert, 1.0F, source, ""});
    };
    sent("physics", RouteSource::Forced);
    sent("physics", RouteSource::Model);
    host.state_.begin_turn("is 9 prime?", {});
    sent("empty", RouteSource::Forced);
    sent("mathematics", RouteSource::Forced);
    api::Surface surface(host);
    const auto   again = [&](int turn, const std::string& expert) {
        host.asked_ = "";
        const json reply = ask(surface, json{{"method", "turn.retry"}, {"params", {{"index", turn}, {"expert", expert}}}}.dump());
        CHECK(reply["ok"] == true);
        return host.asked_;
    };
    CHECK_EQ(again(0, ""), "physics");
    CHECK_EQ(again(1, ""), "the delegator");
    CHECK_EQ(again(2, ""), "the delegator");
    CHECK_EQ(again(3, ""), "the delegator");
    CHECK_EQ(again(4, ""), "the delegator");
    // The one in the box now answers it, whoever did before.
    CHECK_EQ(again(0, "writing"), "writing");
    CHECK_EQ(again(1, "writing"), "writing");
    // As an older page asks, without a word about who.
    CHECK(ask(surface, R"({"method":"turn.retry","params":{"index":0}})")["ok"] == true);
    CHECK_EQ(host.asked_, "physics");
    CHECK(ask(surface, R"({"method":"turn.retry","params":{"index":9}})")["ok"] == false);
}

TEST(the_window_keeps_numbers_of_the_turns_it_sent_and_not_the_turns) {
    // The turn still arriving, held by the window from one push to the next,
    // was copied whole by the state on the next token written to it, inside
    // the token's callback: once for every push. Pushed both ways, nothing
    // but the state holds it after.
    AppState          state;
    const std::size_t at = state.begin_turn("write it", {});
    state.append_reply(at, "Here");
    state.append_reasoning(at, "Plan");
    api::PageTurns            grown;
    api::PageTurns            whole;
    std::weak_ptr<const Turn> sent;
    {
        const Snapshot frame = state.snapshot();
        sent = frame.turns.shared(0);
        CHECK(json::parse(grown.turns_json(frame.turns, true))[0]["reply"] == "Here");
        whole.turns_json(frame.turns, false);
    }
    CHECK_EQ(sent.use_count(), 1L);

    // Still sent as what it adds: written to in the state's own copy.
    state.append_reply(at, " it is");
    TurnAction ran;
    ran.summary = "ran ls";
    state.add_action(at, ran);
    const json grew = json::parse(grown.turns_json(state.snapshot().turns, true))[0];
    CHECK(grew["reply_add"] == " it is");
    CHECK(grew["actions_from"] == 0);
    CHECK(grew["actions"].size() == 1);
    CHECK(!grew.contains("reasoning_add") && !grew.contains("prompt"));
    // Its reply written over, longer than it was, it goes whole.
    state.set_reply(at, "Here it is, and more");
    const json over = json::parse(grown.turns_json(state.snapshot().turns, true))[0];
    CHECK(over["reply"] == "Here it is, and more");
    CHECK(!over.contains("from"));
}

TEST(the_page_that_lost_a_turn_is_sent_every_turn_whole) {
    // The page puts a turn back from the one it kept, and one it lost, by a
    // reload or a push it could not put together, it asks for: sent as what
    // it adds to a turn the page no longer had, it was lost again with every
    // push for as long as a reply streamed.
    StateHost         host;
    const std::size_t at = host.state_.begin_turn("is 7 prime?", {});
    host.state_.append_reply(at, "Yes");
    api::Surface surface(host);
    CHECK(json::parse(surface.page_snapshot(true))["turns"][0]["reply"] == "Yes");
    host.state_.append_reply(at, ", it is.");
    CHECK(json::parse(surface.page_snapshot(true))["turns"][0]["reply_add"] == ", it is.");
    CHECK(json::parse(surface.page_snapshot(true))["turns"][0]["stub"] == true);

    const json asked = ask(surface, R"({"id":3,"method":"page.resend"})");
    CHECK(asked["ok"] == true);
    CHECK(asked["id"] == 3);
    const json again = json::parse(surface.page_snapshot(true))["turns"][0];
    CHECK(again["reply"] == "Yes, it is.");
    CHECK(!again.contains("stub") && !again.contains("from"));
    // And the push after that is sent from it.
    CHECK(json::parse(surface.page_snapshot(true))["turns"][0]["stub"] == true);
}

TEST(the_page_is_sent_a_large_part_once_while_it_stays_the_same) {
    auto edit  = std::make_shared<const PendingEdit>(PendingEdit{"a.py", "a = 1\n", "a = 2\n"});
    auto bench = std::make_shared<const json>(json{{"running", true}, {"models", json::array()}});

    api::PageParts parts;
    Snapshot first;
    first.pending_edit = edit;
    first.bench        = bench;
    CHECK(parts.keep(first).empty());
    CHECK(first.pending_edit == edit);

    // The same again: left out, and named.
    Snapshot again;
    again.pending_edit = edit;
    again.bench        = bench;
    CHECK(parts.keep(again) == json::array({"pending_edit", "bench"}));
    CHECK(again.pending_edit == nullptr);
    CHECK(again.bench == nullptr);

    // A run published again is sent again; an edit answered is gone.
    Snapshot later;
    later.bench = std::make_shared<const json>(*bench);
    CHECK(parts.keep(later).empty());
    CHECK(later.bench != nullptr);
}
