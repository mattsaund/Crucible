// SPDX-License-Identifier: MIT
//
// A chat turn, end to end: the engine, the orchestrator, and a provider that
// answers from a script.
//
// A turn is what Crucible is used for most, and the thing with the most ways
// to end: an answer, a tool and then an answer, an edit the person declined, a
// search, a provider that refused, a Stop. Each leaves the transcript in a
// shape of its own, and the shape is what is pinned here -- the reply, the
// actions above it, the reasoning kept apart, what the next turn remembers --
// along with what the expert was sent each round, which the provider writes
// down as it is asked.
//
// No weights. The expert is a provider on this machine, scripted round by
// round (see scripted_provider.py), so every way a turn can go is one a test
// can walk, in a second. The orchestrator runs as it does under the window,
// on a Python from CRUCIBLE_PYTHON or PATH; with neither, these are skipped.
#include "test_helpers.hpp"

#include <algorithm>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

#include "crucible/engine/engine.hpp"
#include "crucible/llm/remote_model.hpp"
#include "crucible/llm/spend.hpp"
#include "crucible/util/format.hpp"
#include "crucible/util/subprocess.hpp"

namespace {

using json = nlohmann::json;

/// What the system prompt starts with, so a test can find it.
constexpr const char* kSystem = "You are a careful expert.";

/// An MLX folder's template, cut down from Qwen 3.8's: a switch for thinking,
/// and three efforts, "high" read as "xhigh" and anything else refused.
constexpr const char* kQwenTemplate = R"({%- if enable_thinking is undefined or enable_thinking is true %}
    {%- set effort = reasoning_effort|default('xhigh') %}
    {%- if effort == 'high' %}{%- set effort = 'xhigh' %}{%- endif %}
    {%- if effort not in ('xhigh', 'medium', 'low') %}
        {{- raise_exception('Unexpected reasoning effort ' ~ effort) }}
    {%- endif %}
    {{- '<|im_start|>system\nReasoning effort: ' + effort + '<|im_end|>\n' }}
{%- endif %}
{%- for message in messages -%}
{{- '<|im_start|>' + message.role + '\n' + message.content + '<|im_end|>\n' -}}
{%- endfor -%}
{%- if add_generation_prompt -%}{{- '<|im_start|>assistant\n' -}}
{%- if enable_thinking is defined and enable_thinking is false %}{{- '<think>\n\n</think>\n\n' }}{%- endif %}
{%- endif -%})";

/// A Python for the orchestrator and the provider, or empty.
std::string test_python() {
    if (const char* chosen = std::getenv("CRUCIBLE_PYTHON"); chosen != nullptr && *chosen != '\0') {
        return chosen;
    }
    for (const char* name : {"python3", "python"}) {
        if (util::on_path(name)) {
            return name;
        }
    }
    return {};
}

bool has(const std::string& text, const std::string& part) {
    return text.find(part) != std::string::npos;
}

void write_file(const std::filesystem::path& file, const std::string& text) {
    std::filesystem::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << text;
}

std::string read_file(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

/// CRUCIBLE_PYTHON for as long as this lives: the engine starts its
/// orchestrator on it.
class ScopedPython {
public:
    explicit ScopedPython(const std::string& python) {
        if (const char* now = std::getenv("CRUCIBLE_PYTHON"); now != nullptr) {
            previous_ = now;
            had_      = true;
        }
        set_env("CRUCIBLE_PYTHON", python);
    }
    ~ScopedPython() {
        if (had_) {
            set_env("CRUCIBLE_PYTHON", previous_);
        } else {
            unset_env("CRUCIBLE_PYTHON");
        }
    }
    ScopedPython(const ScopedPython&)            = delete;
    ScopedPython& operator=(const ScopedPython&) = delete;

private:
    std::string previous_;
    bool        had_ = false;
};

/// tests/scripted_delegator.py as the MLX delegator's helper, for as long as
/// this lives. See mlx_delegator.hpp.
class ScopedMlxStandIn {
public:
    ScopedMlxStandIn() {
        if (const char* now = std::getenv("CRUCIBLE_MLX_DELEGATOR"); now != nullptr) {
            previous_ = now;
            had_      = true;
        }
        set_env("CRUCIBLE_MLX_DELEGATOR",
                (std::filesystem::path(CRUCIBLE_SOURCE_DIR) / "tests" / "scripted_delegator.py").string());
    }
    ~ScopedMlxStandIn() {
        if (had_) {
            set_env("CRUCIBLE_MLX_DELEGATOR", previous_);
        } else {
            unset_env("CRUCIBLE_MLX_DELEGATOR");
        }
    }
    ScopedMlxStandIn(const ScopedMlxStandIn&)            = delete;
    ScopedMlxStandIn& operator=(const ScopedMlxStandIn&) = delete;

private:
    std::string previous_;
    bool        had_ = false;
};

/// scripted_provider.py, running for as long as this lives.
class ScriptedServer {
public:
    ScriptedServer(const std::filesystem::path& dir, const json& script, const std::string& python)
        : log_(dir / "requests.jsonl") {
        const std::filesystem::path file = dir / "script.json";
        write_file(file, script.dump());
        const std::filesystem::path source =
            std::filesystem::path(CRUCIBLE_SOURCE_DIR) / "tests" / "scripted_provider.py";
        util::Subprocess::Streams streams;
        streams.input  = true;
        streams.errors = dir / "provider.log";
        std::string error;
        if (child_.start({python, "-u", source.string(), file.string(), log_.string()}, {}, {}, error,
                         streams)) {
            std::string line;
            if (child_.read_line(line)) {
                port_ = format::trim(line);
            }
        }
    }
    ~ScriptedServer() {
        child_.close_input();
        child_.wait();
    }
    ScriptedServer(const ScriptedServer&)            = delete;
    ScriptedServer& operator=(const ScriptedServer&) = delete;

    bool        ok() const { return !port_.empty(); }
    std::string url() const { return "http://127.0.0.1:" + port_; }

    /// What each round was sent, in order: the request bodies.
    std::vector<json> requests() const { return entries("body"); }

    /// What was searched for, in order.
    std::vector<std::string> searches() const {
        std::vector<std::string> out;
        for (const json& entry : entries("search")) {
            out.push_back(entry.get<std::string>());
        }
        return out;
    }

    /// Every request as it was logged, the key it carried included.
    std::vector<json> log() const { return entries(nullptr); }

private:
    /// The entries that have `key`, as what is under it; every entry, whole,
    /// for none.
    std::vector<json> entries(const char* key) const {
        std::vector<json> out;
        std::ifstream in(log_);
        std::string line;
        while (std::getline(in, line)) {
            const json entry = json::parse(line, nullptr, false);
            if (entry.is_object() && key == nullptr) {
                out.push_back(entry);
            } else if (entry.is_object() && entry.contains(key)) {
                out.push_back(entry[key]);
            }
        }
        return out;
    }

    util::Subprocess      child_;
    std::filesystem::path log_;
    std::string           port_;
};

/// An engine whose experts are the scripted provider, in a project of its own.
///
/// Two seats, Programming and Writing, each on a model of its own name so a
/// request says which was asked. `adjust` changes the settings before the
/// engine starts.
class Rig {
public:
    explicit Rig(const json& script, const std::function<void(Config&)>& adjust = {},
                 bool with_project = true) {
        const std::string python = test_python();
        if (python.empty()) {
            return;
        }
        home_     = std::make_unique<ScopedDataHome>(dir_.path() / "data");
        chosen_   = std::make_unique<ScopedPython>(python);
        provider_ = std::make_unique<ScriptedServer>(dir_.path(), script, python);
        if (!provider_->ok()) {
            return;
        }
        project_ = dir_.path() / "project";
        std::filesystem::create_directories(project_);

        Config config;
        config.system_prompt = kSystem;
        crucible::Provider scripted;
        scripted.id       = "scripted";
        scripted.name     = "Scripted";
        scripted.kind     = "openai";
        scripted.base_url = provider_->url() + "/v1";
        config.providers.push_back(scripted);
        std::string error;
        for (const auto& [name, keyword] :
             {std::pair<const char*, const char*>{"Programming", "python"}, {"Writing", "readme"}}) {
            Expert seat;
            seat.name     = name;
            seat.blurb    = std::string(name) + ", all of it";
            seat.keywords = {keyword};
            config.roster.add(seat, error);
        }
        config.experts["programming"].model    = "programming-model";
        config.experts["programming"].provider = "scripted";
        config.experts["writing"].model        = "writing-model";
        config.experts["writing"].provider     = "scripted";
        config.tools.search_provider = "searxng";
        config.tools.search_endpoint = provider_->url();
        if (adjust) {
            adjust(config);
        }
        config.resolve_models();

        engine_ = std::make_unique<Engine>(config, state_, [this] { woken(); });
        if (with_project) {
            engine_->set_project(project_);
        }
        engine_->start();
    }

    ~Rig() {
        if (engine_) {
            engine_->stop();
        }
        engine_.reset();
    }

    Rig(const Rig&)            = delete;
    Rig& operator=(const Rig&) = delete;

    bool ready() const { return engine_ != nullptr; }

    /// Ask, and wait for the turn to be over: finished, and the engine idle.
    /// `meanwhile` sees every snapshot taken while it waits.
    Turn ask(const std::string& prompt, std::optional<ExpertId> pinned = std::nullopt,
             std::vector<attach::Attachment> attachments = {},
             const std::function<void(const Snapshot&)>& meanwhile = {}) {
        const std::size_t before = state_.snapshot().turns.size();
        engine_->submit(prompt, std::move(pinned), std::move(attachments));
        const auto started = std::chrono::steady_clock::now();
        for (;;) {
            const Snapshot now = state_.snapshot();
            if (meanwhile) {
                meanwhile(now);
            }
            if (now.turns.size() > before && !now.turns.back().streaming && !engine_->is_busy()) {
                return now.turns.back();
            }
            if (std::chrono::steady_clock::now() - started > std::chrono::seconds(90)) {
                harness::report_failure(__FILE__, __LINE__, "the turn did not finish: " + prompt);
                engine_->cancel();
                return now.turns.empty() ? Turn{} : now.turns.back();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

    Engine&                      engine() { return *engine_; }
    Snapshot                     snapshot() const { return state_.snapshot(); }
    const std::filesystem::path& project() const { return project_; }
    std::vector<json>            requests() const { return provider_->requests(); }
    std::vector<std::string>     searches() const { return provider_->searches(); }
    std::vector<json>            log() const { return provider_->log(); }

    /// Every status line a wake found, without repeats in a row.
    std::vector<std::string> statuses() const {
        const std::lock_guard<std::mutex> lock(seen_mutex_);
        return seen_;
    }

    /// What each wake found the turn doing ("route: Choosing an expert"),
    /// without repeats in a row; "" for nothing.
    std::vector<std::string> doings() const {
        const std::lock_guard<std::mutex> lock(seen_mutex_);
        return doing_;
    }

private:
    void woken() {
        const Snapshot now = state_.snapshot();
        const std::lock_guard<std::mutex> lock(seen_mutex_);
        if (seen_.empty() || seen_.back() != now.status) {
            seen_.push_back(now.status);
        }
        const std::string doing = now.activity ? now.activity->kind + ": " + now.activity->label : std::string();
        if (doing_.empty() || doing_.back() != doing) {
            doing_.push_back(doing);
        }
    }

    TempDir                         dir_;
    std::unique_ptr<ScopedDataHome> home_;
    std::unique_ptr<ScopedPython>   chosen_;
    std::unique_ptr<ScriptedServer> provider_;
    std::filesystem::path           project_;
    AppState                        state_;
    mutable std::mutex              seen_mutex_;
    std::vector<std::string>        seen_;
    std::vector<std::string>        doing_;
    std::unique_ptr<Engine>         engine_;
};

void skipped() { std::printf("      (no Python to run the orchestrator on; skipped)\n"); }

json reply(const std::string& content) { return json{{"content", content}}; }

/// The scripted provider asked as Claude's Messages API is asked: the same
/// server, at .../messages, with a key.
void as_claude(Config& config) {
    config.providers.front().kind    = "anthropic";
    config.providers.front().api_key = "sk-ant-scripted";
}

/// A refusal's stop_details, as the Messages API writes them.
json refusal_details(const json& category, const json& explanation) {
    return json{{"type", "refusal"}, {"category", category}, {"explanation", explanation}};
}

json script(std::initializer_list<json> replies) {
    json out = json::array();
    for (const json& one : replies) {
        out.push_back(one);
    }
    return json{{"replies", out}};
}

/// The text of a message as a request carried it: its content, or the text
/// part of one sent with pictures.
std::string text_of(const json& message) {
    const json& content = message["content"];
    if (content.is_string()) {
        return content.get<std::string>();
    }
    std::string text;
    for (const json& part : content) {
        if (part.value("type", "") == "text") {
            text += part.value("text", "");
        }
    }
    return text;
}

/// How many pictures a message carried.
std::size_t pictures_in(const json& message) {
    std::size_t count = 0;
    if (message["content"].is_array()) {
        for (const json& part : message["content"]) {
            count += part.value("type", "") == "image_url" ? 1 : 0;
        }
    }
    return count;
}

/// Whether `wanted` appear in `seen` in this order, others between allowed.
bool in_order(const std::vector<std::string>& seen, const std::vector<std::string>& wanted) {
    std::size_t at = 0;
    for (const std::string& one : seen) {
        if (at < wanted.size() && one == wanted[at]) {
            ++at;
        }
    }
    return at == wanted.size();
}

}  // namespace

// ---------------------------------------------------------------------------
// One round

TEST(a_turn_with_nothing_to_look_up_is_one_round) {
    Rig rig(script({reply("Paris is the capital of France.")}));
    if (!rig.ready()) {
        skipped();
        return;
    }
    const Turn turn = rig.ask("What is the capital of France?");
    CHECK_EQ(turn.reply, std::string("Paris is the capital of France."));
    CHECK(!turn.failed);
    CHECK(!turn.canceled);
    CHECK(turn.actions.empty());
    CHECK(turn.route.has_value());
    CHECK_EQ(turn.route ? turn.route->expert : std::string(), std::string("programming"));
    CHECK(turn.output_tokens > 0);

    const std::vector<json> requests = rig.requests();
    CHECK_EQ(requests.size(), std::size_t{1});
    const json& messages = requests.at(0)["messages"];
    CHECK_EQ(requests.at(0)["model"].get<std::string>(), std::string("programming-model"));
    CHECK_EQ(messages.size(), std::size_t{2});
    // The configured prompt first, then how replies are drawn, then the
    // tools a trusted folder offers: worked until done, with a way to hand
    // the next step to another expert, and no status line to end on.
    const std::string system = text_of(messages.front());
    CHECK_EQ(messages.front()["role"].get<std::string>(), std::string("system"));
    CHECK(system.rfind(kSystem, 0) == 0);
    CHECK(has(system, "Replies are shown as Markdown. Write math as LaTeX"));
    CHECK(has(system, "You can act on the project, not only describe it."));
    CHECK(has(system, "Keep going, one action a reply, until what was asked is done."));
    CHECK(has(system, "HANDOFF: <the next step>"));
    CHECK(!has(system, "DONE: <what you changed>"));
    CHECK(!has(system, "You can look things up on the internet."));
    CHECK_EQ(text_of(messages.back()), std::string("What is the capital of France?"));

    // Over, and said to be: nobody linked, nothing on the status line.
    const Snapshot after = rig.snapshot();
    CHECK(after.mood == Mood::Idle);
    CHECK_EQ(after.status, std::string());
    CHECK(!after.linked.has_value());
    CHECK_EQ(after.context_size, 128000);
    CHECK(after.context_used > 0);
    CHECK(in_order(rig.statuses(), {"Crucible is reading the prompt", "Programming is reading",
                                    "Programming is answering", ""}));
}

TEST(a_turns_reasoning_is_kept_apart_from_its_reply_and_from_the_next_turn) {
    Rig rig(script({json{{"reasoning", "Six sevens are forty-two."}, {"content", "42."}},
                    reply("<think>carry the one</think>Twelve."), reply("Noted.")}));
    if (!rig.ready()) {
        skipped();
        return;
    }
    // On a channel of its own, as a provider sends it.
    const Turn first = rig.ask("What is six times seven?");
    CHECK_EQ(first.reasoning, std::string("Six sevens are forty-two."));
    CHECK_EQ(first.reply, std::string("42."));
    // And between markers in the answer, as an open model writes it.
    const Turn second = rig.ask("And seven plus five?");
    CHECK_EQ(second.reasoning, std::string("carry the one"));
    CHECK_EQ(second.reply, std::string("Twelve."));

    // The history is what was said, not what was thought.
    rig.ask("Thanks.");
    const json messages = rig.requests().at(2)["messages"];
    CHECK_EQ(messages.size(), std::size_t{6});
    CHECK_EQ(text_of(messages[1]), std::string("What is six times seven?"));
    CHECK_EQ(text_of(messages[2]), std::string("42."));
    CHECK_EQ(text_of(messages[3]), std::string("And seven plus five?"));
    CHECK_EQ(text_of(messages[4]), std::string("Twelve."));
    CHECK_EQ(text_of(messages[5]), std::string("Thanks."));
}

// ---------------------------------------------------------------------------
// Tools

TEST(a_turn_reads_a_file_and_answers_from_what_it_read) {
    Rig rig(script({reply("Let me look.\nREAD: notes.txt"), reply("It is PERIWINKLE.")}));
    if (!rig.ready()) {
        skipped();
        return;
    }
    write_file(rig.project() / "notes.txt", "The code word is PERIWINKLE.\n");
    const Turn turn = rig.ask("What is the code word in notes.txt?");

    // The protocol line comes off; the prose before it stays, a paragraph
    // above the answer.
    CHECK_EQ(turn.reply, std::string("Let me look.\n\nIt is PERIWINKLE."));
    CHECK_EQ(turn.actions.size(), std::size_t{1});
    if (!turn.actions.empty()) {
        CHECK(turn.actions[0].summary.rfind("read notes.txt", 0) == 0);
        CHECK_EQ(turn.actions[0].language, std::string());
    }

    const std::vector<json> requests = rig.requests();
    CHECK_EQ(requests.size(), std::size_t{2});
    const json& second = requests.at(1)["messages"];
    CHECK_EQ(second.size(), std::size_t{4});
    CHECK_EQ(second[2]["role"].get<std::string>(), std::string("assistant"));
    CHECK_EQ(text_of(second[2]), std::string("Let me look.\nREAD: notes.txt"));
    CHECK_EQ(second[3]["role"].get<std::string>(), std::string("user"));
    CHECK(has(text_of(second[3]), "The code word is PERIWINKLE."));
    CHECK(!has(text_of(second[3]), "last action"));

    // The status line says what is being done, by its verb and its argument.
    CHECK(in_order(rig.statuses(), {"Programming is reading", "Programming is answering",
                                    "read notes.txt", "Programming is answering", ""}));
}

TEST(a_turn_is_not_run_the_same_call_again_and_a_second_time_answers_with_no_tools_offered) {
    Rig rig(script({reply("READ: notes.txt"), reply("READ: notes.txt"), reply("READ: notes.txt"),
                    reply("Done.")}));
    if (!rig.ready()) {
        skipped();
        return;
    }
    write_file(rig.project() / "notes.txt", "one line\n");
    const Turn turn = rig.ask("Read notes.txt.");
    CHECK_EQ(turn.actions.size(), std::size_t{1});
    CHECK_EQ(turn.reply, std::string("Done."));
    const std::vector<json> requests = rig.requests();
    CHECK_EQ(requests.size(), std::size_t{4});
    // Told once that nothing has changed, and it keeps its tools.
    const json& third = requests.at(2)["messages"];
    CHECK(has(text_of(third.back()), "You already did exactly that, and its result is above"));
    CHECK(has(text_of(third.front()), "You can act on the project"));
    // A second time, it answers with none.
    const json& fourth = requests.at(3)["messages"];
    CHECK(has(text_of(fourth.back()), "You keep making calls you have already made"));
    CHECK(!has(text_of(fourth.front()), "You can act on the project"));
    CHECK(has(text_of(fourth.front()), kSystem));
}

TEST(a_turn_asks_before_it_writes_and_a_no_leaves_the_file_alone) {
    Rig rig(script({reply("Here it is.\nWRITE: out.txt\n```\nhello\n```"), reply("Left it alone.")}));
    if (!rig.ready()) {
        skipped();
        return;
    }
    std::shared_ptr<const PendingEdit> asked;
    std::string                        shown;
    const Turn turn = rig.ask("Write hello to out.txt.", std::nullopt, {}, [&](const Snapshot& now) {
        if (now.pending_edit && !asked) {
            asked = now.pending_edit;
            shown = now.turns.back().reply;
            CHECK(has(now.status, "waiting on you: out.txt"));
            rig.engine().approve_edit(false);
        }
    });
    CHECK(asked != nullptr);
    if (asked) {
        CHECK_EQ(asked->path, std::string("out.txt"));
        CHECK_EQ(asked->before, std::string());
        CHECK_EQ(asked->after, std::string("hello\n"));
    }
    // The file is not on screen twice while the person decides: the raw
    // call is off the reply before the question goes up.
    CHECK_EQ(shown, std::string("Here it is."));
    CHECK(!std::filesystem::exists(rig.project() / "out.txt"));
    CHECK_EQ(turn.actions.size(), std::size_t{1});
    if (!turn.actions.empty()) {
        CHECK_EQ(turn.actions[0].summary, std::string("declined the edit to out.txt"));
    }
    // What was said about a change that did not happen goes with it.
    CHECK_EQ(turn.reply, std::string("Left it alone."));
    const std::vector<json> requests = rig.requests();
    CHECK_EQ(requests.size(), std::size_t{2});
    CHECK_EQ(text_of(requests.at(1)["messages"].back()),
             std::string("The user declined that edit; the file is unchanged. Do not try the same "
                         "write again. Either explain what you were going to change and why, or "
                         "propose something different."));
    CHECK(rig.snapshot().pending_edit == nullptr);
}

TEST(a_round_that_thinks_for_too_long_is_stopped_and_asked_again) {
    Rig rig(script({reply("READ: notes.txt"), json{{"reasoning", std::string(20000, 'r')}},
                    reply("It says PERIWINKLE, and needs no fix."), reply("DONE")}));
    if (!rig.ready()) {
        skipped();
        return;
    }
    write_file(rig.project() / "notes.txt", "PERIWINKLE\n");
    const Turn turn = rig.ask("Fix the notes if they need it.");
    CHECK(!turn.failed);
    CHECK(!turn.canceled);
    CHECK_EQ(turn.reply, std::string("It says PERIWINKLE, and needs no fix."));
    CHECK(rig.requests().size() >= 3);
}

TEST(a_write_that_changes_nothing_is_not_put_to_the_person) {
    Rig rig(script({reply("WRITE: same.txt\n```\nhello\n```"), reply("It already said that.")}));
    if (!rig.ready()) {
        skipped();
        return;
    }
    write_file(rig.project() / "same.txt", "hello\n");
    bool asked = false;
    const Turn turn = rig.ask("Thanks for that.", std::nullopt, {}, [&](const Snapshot& now) {
        if (now.pending_edit) {
            asked = true;
            rig.engine().approve_edit(false);
        }
    });
    CHECK(!asked);
    CHECK_EQ(turn.reply, std::string("It already said that."));
}

TEST(a_turn_writes_when_the_person_says_yes) {
    Rig rig(script({reply("Here it is.\nWRITE: out.txt\n```\nhello\n```"), reply("Written.")}));
    if (!rig.ready()) {
        skipped();
        return;
    }
    bool asked = false;
    const Turn turn = rig.ask("Write hello to out.txt.", std::nullopt, {}, [&](const Snapshot& now) {
        if (now.pending_edit && !asked) {
            asked = true;
            rig.engine().approve_edit(true);
        }
    });
    CHECK(asked);
    CHECK_EQ(read_file(rig.project() / "out.txt"), std::string("hello\n"));
    CHECK_EQ(turn.reply, std::string("Here it is.\n\nWritten."));
    CHECK_EQ(turn.actions.size(), std::size_t{1});
    if (!turn.actions.empty()) {
        // The diff, colored as the file it is.
        CHECK_EQ(turn.actions[0].language, std::string("out.txt"));
        CHECK(has(turn.actions[0].body, "hello"));
    }
}

TEST(a_turn_writes_without_asking_when_auto_is_on_and_an_edit_that_cannot_apply_is_not_asked) {
    Rig rig(script({reply("WRITE: out.txt\n```\nhello\n```"),
                    reply("EDIT: out.txt\n<<<<<<< SEARCH\nnot in it\n=======\nbye\n>>>>>>> REPLACE"),
                    reply("Done."), reply("It says hello. The edit did not apply.")}),
            [](Config& config) { config.tools.auto_edits = true; });
    if (!rig.ready()) {
        skipped();
        return;
    }
    bool asked = false;
    const Turn turn = rig.ask("Write hello to out.txt.", std::nullopt, {},
                              [&](const Snapshot& now) { asked = asked || now.pending_edit != nullptr; });
    CHECK(!asked);
    CHECK_EQ(read_file(rig.project() / "out.txt"), std::string("hello\n"));
    CHECK_EQ(turn.actions.size(), std::size_t{2});
    // An answer straight after the edit that failed is asked once to face it.
    CHECK(has(text_of(rig.requests().at(3)["messages"].back()), "That last action failed"));
    CHECK_EQ(turn.reply, std::string("It says hello. The edit did not apply."));
}

TEST(an_edit_that_would_not_apply_is_run_rather_than_asked_about) {
    Rig rig(script({reply("EDIT: notes.txt\n<<<<<<< SEARCH\nnot in it\n=======\nbye\n>>>>>>> REPLACE"),
                    reply("Could not."), reply("The line was not in notes.txt, so nothing changed.")}));
    if (!rig.ready()) {
        skipped();
        return;
    }
    write_file(rig.project() / "notes.txt", "one line\n");
    bool asked = false;
    const Turn turn = rig.ask("Change notes.txt.", std::nullopt, {},
                              [&](const Snapshot& now) { asked = asked || now.pending_edit != nullptr; });
    CHECK(!asked);
    CHECK_EQ(read_file(rig.project() / "notes.txt"), std::string("one line\n"));
    CHECK_EQ(turn.actions.size(), std::size_t{1});
    CHECK_EQ(turn.reply, std::string("The line was not in notes.txt, so nothing changed."));
}

TEST(a_turn_out_of_actions_answers_from_what_it_has_with_no_tools_offered) {
    // Four different reads with "Actions per prompt" at three: the fourth is
    // not run, and the round after it answers.
    json replies = json::array();
    for (int i = 0; i < 4; ++i) {
        replies.push_back(reply("READ: f" + std::to_string(i) + ".txt"));
    }
    replies.push_back(reply("William Shakespeare."));
    Rig rig(json{{"replies", replies}}, [](Config& config) { config.tools.actions = 3; });
    if (!rig.ready()) {
        skipped();
        return;
    }
    const Turn turn = rig.ask("Who wrote Hamlet?");
    CHECK_EQ(turn.actions.size(), std::size_t{3});
    CHECK_EQ(turn.reply, std::string("William Shakespeare."));
    CHECK(!turn.failed);

    const std::vector<json> requests = rig.requests();
    CHECK_EQ(requests.size(), std::size_t{5});
    const std::string last = "That was the last action this request may take.";
    CHECK(!has(text_of(requests.at(2)["messages"].back()), last));
    CHECK(has(text_of(requests.at(3)["messages"].back()), last));
    const json& answering = requests.at(4)["messages"];
    CHECK_EQ(text_of(answering[answering.size() - 2]), std::string("READ: f3.txt"));
    CHECK(has(text_of(answering.back()), "That was not run: this request has used all the actions"));
    CHECK(has(text_of(requests.at(3)["messages"].front()), "You can act on the project"));
    CHECK(!has(text_of(answering.front()), "You can act on the project"));

    // The history keeps the answer.
    rig.ask("Thanks.");
    const json next = rig.requests().at(5)["messages"];
    CHECK_EQ(next.size(), std::size_t{4});
    CHECK_EQ(text_of(next[2]), std::string("William Shakespeare."));
}

TEST(a_turn_works_past_a_dozen_actions_until_it_answers) {
    // Twenty reads in one prompt, where a turn once stopped at twelve.
    json replies = json::array();
    for (int i = 0; i < 20; ++i) {
        replies.push_back(reply("READ: f" + std::to_string(i) + ".txt"));
    }
    replies.push_back(reply("Twenty files, and none of them is Hamlet."));
    Rig rig(json{{"replies", replies}});
    if (!rig.ready()) {
        skipped();
        return;
    }
    for (int i = 0; i < 20; ++i) {
        write_file(rig.project() / ("f" + std::to_string(i) + ".txt"), "line " + std::to_string(i) + "\n");
    }
    const Turn turn = rig.ask("Read them all.");
    CHECK_EQ(turn.actions.size(), std::size_t{20});
    CHECK_EQ(turn.reply, std::string("Twenty files, and none of them is Hamlet."));
    CHECK(!turn.failed);
    // Each round continues the one before it under the same instructions, so
    // a model reads only what is new. Nothing here is near filling the context.
    const std::vector<json> requests = rig.requests();
    CHECK_EQ(text_of(requests.back()["messages"].front()), text_of(requests.front()["messages"].front()));
    CHECK_EQ(requests.back()["messages"].size(), std::size_t{42});
}

TEST(a_turn_that_calls_even_with_no_tools_offered_says_so_and_remembers_what_the_expert_said) {
    json replies = json::array();
    for (int i = 0; i < 4; ++i) {
        replies.push_back(reply("READ: f" + std::to_string(i) + ".txt"));
    }
    Rig rig(json{{"replies", replies}}, [](Config& config) { config.tools.actions = 2; });
    if (!rig.ready()) {
        skipped();
        return;
    }
    const Turn turn = rig.ask("Read everything.");
    // A call left where the answer goes is never shown as the answer.
    CHECK_EQ(turn.reply, std::string("(used all the actions this request may take. Ask again to carry "
                                     "on, or raise \"Actions per prompt\" in Settings, Tools)"));
    CHECK(!turn.failed);
    CHECK_EQ(rig.requests().size(), std::size_t{4});

    // The history keeps what the expert said, not what was said about it.
    rig.ask("Well?");
    const json next = rig.requests().at(4)["messages"];
    CHECK_EQ(next.size(), std::size_t{4});
    CHECK_EQ(text_of(next[2]), std::string("READ: f3.txt"));
}

TEST(a_turn_without_a_project_has_no_tools_and_one_round) {
    Rig rig(script({reply("READ: notes.txt")}), {}, /*with_project=*/false);
    if (!rig.ready()) {
        skipped();
        return;
    }
    const Turn turn = rig.ask("Read notes.txt.");
    CHECK(turn.actions.empty());
    CHECK_EQ(turn.reply, std::string("(reached for the project with no folder open. Open one to let it work there)"));
    const std::vector<json> requests = rig.requests();
    CHECK_EQ(requests.size(), std::size_t{1});
    CHECK(!has(text_of(requests.at(0)["messages"].front()), "You can act on the project"));
}

TEST(a_picture_a_tool_read_goes_to_a_model_that_sees_and_stays_for_the_turn) {
    Rig rig(script({reply("READ: chart.png"), reply("LIST: ."), reply("A chart.")}));
    if (!rig.ready()) {
        skipped();
        return;
    }
    write_file(rig.project() / "chart.png", std::string("\x89PNG\r\n\x1a\n-not-really-a-png", 25));
    const Turn turn = rig.ask("What is in chart.png?");
    CHECK_EQ(turn.reply, std::string("A chart."));
    CHECK_EQ(turn.actions.size(), std::size_t{2});
    if (!turn.actions.empty()) {
        CHECK(has(turn.actions[0].picture, "chart.png"));
    }
    const std::vector<json> requests = rig.requests();
    CHECK_EQ(requests.size(), std::size_t{3});
    const json& second = requests.at(1)["messages"];
    CHECK_EQ(pictures_in(second.back()), std::size_t{1});
    CHECK(!has(text_of(second.back()), "cannot see the picture"));
    // Sent again with every round after it, in the place it was handed back.
    const json& third = requests.at(2)["messages"];
    CHECK_EQ(pictures_in(third[third.size() - 3]), std::size_t{1});
    CHECK_EQ(pictures_in(third.back()), std::size_t{0});
}

// ---------------------------------------------------------------------------
// Search

TEST(a_turn_searches_and_is_told_when_it_asks_for_the_same_search_again) {
    Rig rig(json{{"replies", {reply("SEARCH: capital of France"), reply("SEARCH: capital of France"),
                              reply("Paris.")}},
                 {"results", {{{"title", "Paris"}, {"url", "https://example.org/paris"},
                               {"content", "Paris is the capital of France."}}}}},
            [](Config& config) { config.tools.web_search = true; });
    if (!rig.ready()) {
        skipped();
        return;
    }
    const Turn turn = rig.ask("What is the capital of France?");
    CHECK_EQ(turn.reply, std::string("Paris."));
    CHECK_EQ(turn.actions.size(), std::size_t{1});
    if (!turn.actions.empty()) {
        CHECK_EQ(turn.actions[0].summary, std::string("searched \"capital of France\": 1 result from searxng"));
    }
    CHECK_EQ(rig.searches().size(), std::size_t{1});

    const std::vector<json> requests = rig.requests();
    CHECK_EQ(requests.size(), std::size_t{3});
    CHECK(has(text_of(requests.at(0)["messages"].front()), "You can look things up on the internet."));
    const std::string found = text_of(requests.at(1)["messages"].back());
    CHECK(found.rfind("Web search results for \"capital of France\":", 0) == 0);
    CHECK(has(found, "https://example.org/paris"));
    CHECK(!has(found, "This was the last search available."));
    CHECK_EQ(text_of(requests.at(2)["messages"].back()),
             std::string("You have already searched for \"capital of France\" and been given the "
                         "results above.\n\nThis was the last search available. Answer now from what "
                         "you have, and say plainly if it is not enough."));
    // Asked for twice, it is told so, and with a folder open it still has
    // its other tools to carry on with.
    CHECK(has(text_of(requests.at(2)["messages"].front()), "You can act on the project"));
    CHECK(in_order(rig.statuses(), {"searching for \"capital of France\"",
                                    "already searched for \"capital of France\""}));
}

TEST(a_turn_that_keeps_searching_is_asked_to_answer_and_says_why_when_it_will_not) {
    // No project: the search's own rounds, Settings' two and the answer, and
    // then one with no tools offered.
    Rig rig(json{{"replies", {reply("SEARCH: one"), reply("SEARCH: two"), reply("SEARCH: three"),
                              reply("SEARCH: four")}},
                 {"results", json::array()}},
            [](Config& config) { config.tools.web_search = true; }, /*with_project=*/false);
    if (!rig.ready()) {
        skipped();
        return;
    }
    const Turn turn = rig.ask("Find things.");
    CHECK_EQ(turn.reply, std::string("(kept searching instead of answering. Raise \"Searches per "
                                     "prompt\" in Settings, Tools)"));
    CHECK_EQ(turn.actions.size(), std::size_t{2});
    if (turn.actions.size() == 2) {
        CHECK_EQ(turn.actions[0].summary, std::string("searched \"one\": nothing found for \"one\""));
    }
    CHECK_EQ(rig.searches().size(), std::size_t{2});
    const std::vector<json> requests = rig.requests();
    CHECK_EQ(requests.size(), std::size_t{4});
    CHECK(has(text_of(requests.at(2)["messages"].back()), "This was the last search available."));
    CHECK(!has(text_of(requests.at(1)["messages"].back()), "This was the last search available."));
    CHECK(has(text_of(requests.at(2)["messages"].front()), "You can look things up on the internet."));
    CHECK(has(text_of(requests.at(3)["messages"].back()), "There are no searches left for this request."));
    CHECK(!has(text_of(requests.at(3)["messages"].front()), "You can look things up on the internet."));
}

// ---------------------------------------------------------------------------
// Turns that end without an answer

TEST(a_turn_with_no_answer_says_which_setting_to_look_at) {
    // Nothing said is asked about twice before it is taken for the end.
    Rig rig(script({json{{"reasoning", "Let me think about this at length."}, {"finish", "length"}},
                    json{{"content", ""}, {"tokens", 3}}, json{{"content", ""}, {"tokens", 3}},
                    json{{"content", ""}, {"tokens", 3}}}));
    if (!rig.ready()) {
        skipped();
        return;
    }
    const Turn thought = rig.ask("A hard question.");
    CHECK_EQ(thought.reply, std::string("(thought until \"Longest reply\" ran out. Raise it in Settings, "
                                        "Generation, or lower the effort)"));
    CHECK(!thought.failed);
    const Turn quiet = rig.ask("Another.");
    CHECK_EQ(quiet.reply, std::string("(stopped without answering)"));
    // Neither is history: there was nothing said to remember.
    rig.ask("Hello?");
    CHECK_EQ(rig.requests().at(4)["messages"].size(), std::size_t{2});
}

TEST(a_provider_that_fails_fails_the_turn_and_it_is_not_remembered) {
    Rig rig(script({json{{"status", 500}, {"error", "the scripted server fell over"}},
                    reply("Fine now.")}));
    if (!rig.ready()) {
        skipped();
        return;
    }
    const Turn failed = rig.ask("Hello.");
    CHECK(failed.failed);
    CHECK(has(failed.reply, "the scripted server fell over"));
    CHECK(has(failed.reply, "Scripted is having trouble (HTTP 500)"));
    CHECK(rig.snapshot().mood == Mood::Error);
    CHECK(!rig.snapshot().linked.has_value());

    const Turn next = rig.ask("Hello again.");
    CHECK_EQ(next.reply, std::string("Fine now."));
    CHECK_EQ(rig.requests().at(1)["messages"].size(), std::size_t{2});
}

TEST(an_answer_cut_short_keeps_what_came_and_says_why) {
    Rig rig(script({json{{"content", "Half an ans"}, {"error", "overloaded"}}}));
    if (!rig.ready()) {
        skipped();
        return;
    }
    const Turn turn = rig.ask("Tell me everything.");
    CHECK(turn.failed);
    CHECK_EQ(turn.reply, std::string("Half an ans"));
    CHECK_EQ(turn.actions.size(), std::size_t{1});
    if (!turn.actions.empty()) {
        CHECK(turn.actions[0].summary.rfind("cut short: ", 0) == 0);
        CHECK(has(turn.actions[0].summary, "overloaded"));
    }
}

TEST(a_refusal_takes_back_what_had_streamed) {
    Rig rig(script({json{{"content", "Sure, here is"}, {"finish", "refusal"}}}));
    if (!rig.ready()) {
        skipped();
        return;
    }
    const Turn turn = rig.ask("Something it will not do.");
    CHECK(turn.failed);
    CHECK_EQ(turn.reply, std::string("programming-model declined this request"));
    CHECK(turn.actions.empty());
}

TEST(a_refusal_in_the_chat_completions_words_is_a_refusal_and_is_not_remembered) {
    Rig rig(script({json{{"refusal", "I'm sorry, I can't help with that."}, {"pieces", 3}},
                    json{{"content", "Sure, here is"}, {"finish", "content_filter"}},
                    json{{"refusal", "I can't help with that either."}, {"whole", true}},
                    reply("Fine.")}));
    if (!rig.ready()) {
        skipped();
        return;
    }
    // OpenAI's models decline in a field of their own, which is shown as
    // their reason.
    const Turn refused = rig.ask("Something it will not do.");
    CHECK(refused.failed);
    CHECK_EQ(refused.reply,
             std::string("programming-model declined this request (I'm sorry, I can't help with that.)"));
    CHECK(refused.actions.empty());
    CHECK(rig.snapshot().mood == Mood::Error);

    // A filter in front of the model, after it had started: what came is not
    // left on screen as an answer.
    const Turn filtered = rig.ask("Something else it will not do.");
    CHECK(filtered.failed);
    CHECK_EQ(filtered.reply, std::string("programming-model declined this request (content filter)"));

    // And from a server that answers whole rather than streaming.
    const Turn whole = rig.ask("Once more.");
    CHECK(whole.failed);
    CHECK_EQ(whole.reply, std::string("programming-model declined this request (I can't help with that either.)"));

    // Asked again, the model is not shown the requests it declined: sent
    // back, they would only be declined again.
    rig.ask("Hello?");
    const json messages = rig.requests().at(3)["messages"];
    CHECK_EQ(messages.size(), std::size_t{2});
    CHECK_EQ(text_of(messages.back()), std::string("Hello?"));
}

TEST(a_refusal_after_an_action_keeps_what_came_before_and_says_why) {
    Rig rig(script({reply("Let me look.\nREAD: notes.txt"),
                    json{{"content", "It says"}, {"finish", "content_filter"}}}));
    if (!rig.ready()) {
        skipped();
        return;
    }
    write_file(rig.project() / "notes.txt", "one line\n");
    const Turn turn = rig.ask("What is in notes.txt?");
    CHECK(turn.failed);
    // What the first round said stands; the second round's start does not,
    // and why it stopped is said above the reply rather than lost.
    CHECK_EQ(turn.reply, std::string("Let me look."));
    CHECK_EQ(turn.actions.size(), std::size_t{2});
    if (turn.actions.size() == 2) {
        CHECK(turn.actions[0].summary.rfind("read notes.txt", 0) == 0);
        CHECK_EQ(turn.actions[1].summary,
                 std::string("programming-model declined this request (content filter)"));
    }
}

TEST(a_server_that_does_not_stream_is_answered_all_the_same) {
    Rig rig(script({json{{"content", "Paris."}, {"reasoning", "The capital."}, {"whole", true}}}));
    if (!rig.ready()) {
        skipped();
        return;
    }
    const Turn turn = rig.ask("What is the capital of France?");
    CHECK(!turn.failed);
    CHECK_EQ(turn.reply, std::string("Paris."));
    CHECK_EQ(turn.reasoning, std::string("The capital."));
    CHECK(turn.output_tokens > 0);
}

TEST(a_claude_refusal_takes_back_what_had_streamed_and_says_why) {
    Rig rig(script({json{{"content", "Sure, here is how"}, {"pieces", 3}, {"finish", "refusal"},
                         {"details", refusal_details("cyber", "This request was declined because it could "
                                                              "enable cyber harm.")}},
                    // A refusal that maps to no named category says nothing more.
                    json{{"finish", "refusal"}, {"details", refusal_details(nullptr, nullptr)}},
                    reply("Fine.")}),
            as_claude);
    if (!rig.ready()) {
        skipped();
        return;
    }
    const Turn turn = rig.ask("Something it will not do.");
    CHECK(turn.failed);
    CHECK_EQ(turn.reply, std::string("programming-model declined this request (cyber: This request was "
                                     "declined because it could enable cyber harm.)"));
    CHECK(turn.actions.empty());

    const Turn bare = rig.ask("Something else it will not do.");
    CHECK(bare.failed);
    CHECK_EQ(bare.reply, std::string("programming-model declined this request"));

    // What the API asks: the turn that was declined is not sent again.
    const Turn fine = rig.ask("Hello?");
    CHECK_EQ(fine.reply, std::string("Fine."));
    const json asked = rig.requests().at(2);
    CHECK_EQ(asked["messages"].size(), std::size_t{1});
    CHECK_EQ(text_of(asked["messages"][0]), std::string("Hello?"));
    CHECK(asked["system"].get<std::string>().rfind(kSystem, 0) == 0);
    // Asked as Claude is: at .../messages, with the key in its own header.
    const std::vector<json> log = rig.log();
    const auto posted = std::find_if(log.begin(), log.end(), [](const json& e) { return e.contains("body"); });
    CHECK(posted != log.end());
    if (posted != log.end()) {
        CHECK(has((*posted)["path"].get<std::string>(), "/messages"));
        CHECK_EQ((*posted)["headers"].value("x-api-key", ""), std::string("sk-ant-scripted"));
    }
}

TEST(a_reply_another_claude_wrote_says_so_and_is_counted_as_its) {
    const std::string asked  = "programming-model";
    const std::string backup = "claude-opus-4-8";
    Rig rig(script({// The one asked declined before writing anything.
                    json{{"fallback", backup}, {"content", "Here it is."}},
                    // It declined partway: what it wrote stands, and the other
                    // carries on from there.
                    json{{"declined", "First half, "}, {"fallback", backup}, {"content", "second half."}},
                    // A conversation that fell back before goes straight to the
                    // model that answered it then.
                    json{{"sticky", backup}, {"content", "Again."}},
                    // Both declined.
                    json{{"fallback", backup}, {"finish", "refusal"},
                         {"details", refusal_details("bio", nullptr)}},
                    // A reply that came whole.
                    json{{"fallback", backup}, {"content", "Whole."}, {"whole", true}}}),
            as_claude);
    if (!rig.ready()) {
        skipped();
        return;
    }
    const std::string handed = asked + " declined, " + backup + " answered";
    const auto first_summary = [](const Turn& turn) {
        return turn.actions.empty() ? std::string() : turn.actions[0].summary;
    };

    const Turn before = rig.ask("Question one.");
    CHECK(!before.failed);
    CHECK_EQ(before.reply, std::string("Here it is."));
    CHECK_EQ(before.actions.size(), std::size_t{1});
    CHECK_EQ(first_summary(before), handed);

    const Turn partway = rig.ask("Question two.");
    CHECK(!partway.failed);
    CHECK_EQ(partway.reply, std::string("First half, second half."));
    CHECK_EQ(first_summary(partway), handed);

    const Turn sticky = rig.ask("Question three.");
    CHECK_EQ(sticky.reply, std::string("Again."));
    CHECK_EQ(first_summary(sticky), backup + " answered in place of " + asked);

    // No claim that anybody answered, and both are named.
    const Turn both = rig.ask("Question four.");
    CHECK(both.failed);
    CHECK_EQ(both.reply, asked + " and " + backup + " declined this request (bio)");
    CHECK(both.actions.empty());

    const Turn whole = rig.ask("Question five.");
    CHECK_EQ(whole.reply, std::string("Whole."));
    CHECK_EQ(first_summary(whole), handed);

    // The history holds what was answered, whoever answered it, and not the
    // request both declined.
    const json messages = rig.requests().at(4)["messages"];
    CHECK_EQ(messages.size(), std::size_t{7});
    CHECK_EQ(text_of(messages[3]), std::string("First half, second half."));
    CHECK_EQ(text_of(messages[6]), std::string("Question five."));

    // Each model that ran is counted under its own name: the one asked ran
    // four times, the one in its place five.
    std::uint64_t asked_requests  = 0;
    std::uint64_t backup_requests = 0;
    std::uint64_t backup_output   = 0;
    for (const spend::Model& model : rig.engine().spending()) {
        if (model.model == asked) {
            asked_requests = model.session.requests;
        } else if (model.model == backup) {
            backup_requests = model.session.requests;
            backup_output   = model.session.output;
        }
    }
    CHECK_EQ(asked_requests, std::uint64_t{4});
    CHECK_EQ(backup_requests, std::uint64_t{5});
    CHECK(backup_output > 0);
}

TEST(gemini_is_asked_at_its_door_without_sampling_and_with_the_effort) {
    Rig rig(json{{"replies", {reply("Hi.")}},
                 {"models", {{"programming-model", {{"name", "models/programming-model"},
                                                    {"inputTokenLimit", 1048576},
                                                    {"outputTokenLimit", 65536}}}}}},
            [](Config& config) {
                // Google's address, below the scripted server's own.
                config.providers.front().base_url += "/generativelanguage.googleapis.com/v1beta/openai";
                config.providers.front().api_key = "gemini-scripted";
                config.reasoning_effort          = "high";
            });
    if (!rig.ready()) {
        skipped();
        return;
    }
    const Turn turn = rig.ask("Hello.");
    CHECK_EQ(turn.reply, std::string("Hi."));
    const json body = rig.requests().at(0);
    // Left at its own temperature, which Google asks of Gemini 3, and told
    // how hard to think in the one word its door takes for it.
    CHECK(!body.contains("temperature"));
    CHECK(!body.contains("top_p"));
    CHECK_EQ(body.value("reasoning_effort", ""), std::string("high"));
    CHECK(!has(text_of(body["messages"][0]), "Reasoning:"));
    CHECK(body["stream"].get<bool>());
    CHECK(body["stream_options"]["include_usage"].get<bool>());

    // The model's own entry is asked beside the door, with the key in Google's
    // own header; the door with a bearer token.
    bool asked_entry = false;
    bool asked_door  = false;
    for (const json& entry : rig.log()) {
        if (entry.contains("get") && has(entry["get"].get<std::string>(), "/v1beta/models/programming-model")) {
            asked_entry = entry["headers"].value("x-goog-api-key", "") == "gemini-scripted"
                       && !entry["headers"].contains("authorization");
        }
        if (entry.contains("body")) {
            asked_door = has(entry["path"].get<std::string>(), "/v1beta/openai/chat/completions")
                      && entry["headers"].value("authorization", "") == "Bearer gemini-scripted";
        }
    }
    CHECK(asked_entry);
    CHECK(asked_door);
    CHECK_EQ(rig.snapshot().context_size, 1048576);
}

TEST(an_mlx_model_is_told_the_effort_and_thinking_its_own_template_takes) {
    // MLX's server stood in for by the scripted one: the client asks it as
    // it would ask MLX's, and what its folder's template takes shapes that.
    const std::string python = test_python();
    if (python.empty()) {
        skipped();
        return;
    }
    TempDir dir;
    const std::filesystem::path folder = dir.path() / "Qwen-MLX";
    write_file(folder / "config.json", "{}");
    write_file(folder / "chat_template.jinja", kQwenTemplate);
    ScriptedServer server(dir.path(), script({reply("One."), reply("Two.")}), python);
    if (!server.ok()) {
        skipped();
        return;
    }
    remote::Hub hub;
    ChatModel*  model = hub.local_server(server.url() + "/v1", 4096, folder);
    // What the box offers for it, and what the turn's instructions say.
    CHECK(model->reasoning().can_switch());
    CHECK(model->takes_effort());
    const std::vector<ChatMessage> messages{{"user", "Hello"}};
    const ModelParams              params;
    const ChatSink                 sink;
    CHECK(model->chat(ChatRequest{messages, params, "high", ""}, sink).error.empty());
    CHECK(model->chat(ChatRequest{messages, params, "high", "off"}, sink).error.empty());
    const std::vector<json> asked = server.requests();
    CHECK_EQ(asked.size(), std::size_t{2});
    if (asked.size() == 2) {
        // The level its template takes, where MLX's server hands it on.
        CHECK_EQ(asked[0]["chat_template_kwargs"].value("reasoning_effort", ""), std::string("xhigh"));
        // And thinking switched off where it is told so.
        CHECK(!asked[1]["chat_template_kwargs"].value("enable_thinking", true));
        CHECK(!asked[1].contains("reasoning_effort"));
    }
}

TEST(what_a_claude_takes_is_kept_once_its_models_api_has_said_and_by_the_key_that_asked) {
    const std::string python = test_python();
    if (python.empty()) {
        skipped();
        return;
    }
    TempDir    dir;
    const json entry{{"id", "claude-kept"},
                     {"capabilities", json::parse(R"({"effort": {"supported": true, "low": {"supported": true},
                         "medium": {"supported": true}, "high": {"supported": true}},
                         "thinking": {"supported": true, "types": {"adaptive": {"supported": true},
                         "disabled": {"supported": true}}}})")}};
    // Rate limited the first time it is asked, and answered after that.
    ScriptedServer server(dir.path(),
                          json{{"replies", json::array()},
                               {"models", {{"claude-kept", json::array({json{{"status", 429}, {"error", "slow down"}},
                                                                        entry})}}}},
                          python);
    if (!server.ok()) {
        skipped();
        return;
    }
    const auto asked = [&server] {
        std::size_t count = 0;
        for (const json& one : server.log()) {
            count += one.contains("get") ? 1 : 0;
        }
        return count;
    };
    Provider claude;
    claude.id       = "scripted";
    claude.name     = "Scripted";
    claude.kind     = "anthropic";
    claude.base_url = server.url();
    bool settled    = true;

    // No key yet: nothing to ask with, and asked again once there is one.
    claude.api_key = "env:CRUCIBLE_TEST_KEY_NOBODY_SET";
    CHECK(remote::provider_profile(claude, "claude-kept", settled).levels.empty());
    CHECK(!settled);
    CHECK_EQ(asked(), std::size_t{0});
    // A rate limit says nothing about the model.
    claude.api_key = "sk-ant-first";
    CHECK(remote::provider_profile(claude, "claude-kept", settled).levels.empty());
    CHECK(!settled);
    CHECK_EQ(asked(), std::size_t{1});
    // An answer is kept, and not asked for again.
    CHECK_EQ(remote::provider_profile(claude, "claude-kept", settled).levels.size(), std::size_t{3});
    CHECK(settled);
    CHECK(remote::provider_profile(claude, "claude-kept", settled).can_switch());
    CHECK(settled);
    CHECK_EQ(asked(), std::size_t{2});
    // Another key may see other models, so it asks for itself.
    claude.api_key = "sk-ant-second";
    CHECK_EQ(remote::provider_profile(claude, "claude-kept", settled).levels.size(), std::size_t{3});
    CHECK_EQ(asked(), std::size_t{3});
}

TEST(stop_ends_a_turn_mid_answer_and_it_is_not_remembered) {
    Rig rig(script({json{{"content", "one two three four five six seven eight"}, {"pieces", 8},
                         {"pause", 0.3}},
                    reply("Fine.")}));
    if (!rig.ready()) {
        skipped();
        return;
    }
    bool stopped = false;
    const Turn turn = rig.ask("Count.", std::nullopt, {}, [&](const Snapshot& now) {
        if (!stopped && !now.turns.empty() && !now.turns.back().reply.empty()) {
            stopped = true;
            rig.engine().cancel();
        }
    });
    CHECK(stopped);
    CHECK(turn.canceled);
    CHECK(!turn.failed);
    CHECK(!turn.reply.empty());
    CHECK(std::string("one two three four five six seven eight").rfind(turn.reply, 0) == 0);
    CHECK_EQ(rig.snapshot().status, std::string("canceled"));
    rig.ask("Again.");
    CHECK_EQ(rig.requests().at(1)["messages"].size(), std::size_t{2});
}

// ---------------------------------------------------------------------------
// Who answers, and what fits

TEST(a_pinned_turn_goes_to_its_expert_and_an_attachment_steers_the_route) {
    Rig rig(script({reply("Writing here."), reply("Read it."), reply("Programming here.")}));
    if (!rig.ready()) {
        skipped();
        return;
    }
    const Turn pinned = rig.ask("Who is this?", ExpertId("writing"));
    CHECK(pinned.route && pinned.route->source == RouteSource::Forced);
    CHECK_EQ(rig.requests().at(0)["model"].get<std::string>(), std::string("writing-model"));

    // The names of what was attached are part of what is routed on, and
    // what it says goes above the question.
    write_file(rig.project() / "readme.md", "# The attached text\n");
    attach::Attachment one;
    one.path  = (rig.project() / "readme.md").string();
    one.name  = "readme.md";
    one.kind  = attach::kind_of(one.path);
    one.label = attach::label_for(one.path);
    const Turn routed = rig.ask("What does this say?", std::nullopt, {one});
    CHECK(routed.route && routed.route->expert == "writing");
    CHECK(routed.route && routed.route->source == RouteSource::Keyword);
    CHECK_EQ(routed.attachments.size(), std::size_t{1});
    const json asked = rig.requests().at(1)["messages"].back();
    CHECK(has(text_of(asked), "# The attached text"));
    CHECK(text_of(asked).size() > std::string("What does this say?").size());
    CHECK(text_of(asked).rfind("What does this say?") == text_of(asked).size() - 19);

    // Nothing attached, nothing matched: the first seat with a model.
    const Turn fallback = rig.ask("What does this say?");
    CHECK(fallback.route && fallback.route->expert == "programming");
}

TEST(a_turn_says_what_it_is_doing_from_the_moment_it_is_sent) {
    Rig rig(script({reply("Routed."), reply("Pinned.")}));
    if (!rig.ready()) {
        skipped();
        return;
    }
    // Routed: the delegator choosing, from the first wake the turn brings,
    // and then the expert it chose. These experts are a provider's, so it
    // waits on them rather than reading the prompt itself.
    (void)rig.ask("What is the capital of France?");
    const std::vector<std::string> routed = rig.doings();
    const auto at = [&routed](const std::string& what) {
        return std::find(routed.begin(), routed.end(), what) - routed.begin();
    };
    CHECK(at("route: Choosing an expert") < static_cast<std::ptrdiff_t>(routed.size()));
    CHECK(at("read: Waiting") < static_cast<std::ptrdiff_t>(routed.size()));
    CHECK(at("route: Choosing an expert") < at("read: Waiting"));
    // The first thing the turn's first wake says, before anything else.
    CHECK(routed.size() > 1 && routed.at(1) == "route: Choosing an expert");
    // Sent to one expert: that expert, at once, and never the delegator.
    const std::size_t before = rig.doings().size();
    (void)rig.ask("Who is this?", ExpertId("writing"));
    const std::vector<std::string> all = rig.doings();
    const std::vector<std::string> pinned(all.begin() + static_cast<std::ptrdiff_t>(before), all.end());
    CHECK(!pinned.empty() && pinned.front() == "read: Waiting");
    CHECK(std::find(pinned.begin(), pinned.end(), "route: Choosing an expert") == pinned.end());
    // Nothing once the turn is over.
    CHECK(!rig.snapshot().activity.has_value());
}

TEST(an_mlx_delegator_routes_the_turn_from_a_helper_of_its_own) {
    // The delegator is an MLX folder. Its helper is started for the first
    // prompt and asked to format and score as a GGUF delegator is, and its
    // scores decide. The stand-in (tests/scripted_delegator.py) likes Writing
    // best, where the words alone would say Programming, and likes answering.
    TempDir models;
    const std::filesystem::path folder = models.path() / "Tiny-MLX";
    write_file(folder / "config.json", "{}");
    write_file(folder / "model.safetensors", "weights");
    write_file(folder / "scripted.json",
               json{{"scores", {{"Writing", -0.1}, {"Answer", -0.1}}}, {"otherwise", -6.0}}.dump());
    const ScopedMlxStandIn stand_in;
    Rig rig(script({reply("A loop repeats a block.")}),
            [&folder](Config& config) { config.router.model = folder.string(); });
    if (!rig.ready()) {
        skipped();
        return;
    }
    const Turn turn = rig.ask("How do I write a python loop?");
    CHECK_EQ(turn.reply, std::string("A loop repeats a block."));
    CHECK(turn.route && turn.route->expert == "writing");
    CHECK(turn.route && turn.route->source == RouteSource::Model);

    bool formatted = false;
    bool scored    = false;
    std::ifstream requests(folder / "requests.jsonl");
    for (std::string line; std::getline(requests, line);) {
        const json one = json::parse(line);
        formatted = formatted || one.value("method", "") == "format";
        scored    = scored || (one.value("method", "") == "score" && !one.value("prefix", "").empty());
    }
    CHECK(formatted);
    CHECK(scored);

    // In memory as the delegator, and gone once the delegator is set to none.
    const auto delegating = [&rig] {
        const Snapshot now = rig.snapshot();
        return std::any_of(now.local_models.begin(), now.local_models.end(),
                           [](const LocalModel& m) { return m.delegator && m.file == "Tiny-MLX"; });
    };
    CHECK(delegating());
    Config changed = rig.engine().config();
    changed.router.model.clear();
    rig.engine().apply_config(changed);
    const auto asked_at = std::chrono::steady_clock::now();
    while (delegating() && std::chrono::steady_clock::now() - asked_at < std::chrono::seconds(10)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(!delegating());
}

TEST(a_turn_with_no_model_to_answer_says_so) {
    Rig rig(script({}), [](Config& config) {
        config.experts["programming"].model.clear();
        config.experts["programming"].provider.clear();
        config.experts["writing"].model.clear();
        config.experts["writing"].provider.clear();
    });
    if (!rig.ready()) {
        skipped();
        return;
    }
    const Turn turn = rig.ask("Anyone?");
    CHECK(turn.failed);
    CHECK_EQ(turn.reply, std::string("No expert has a model. Add one in Settings, Experts."));
    CHECK(rig.snapshot().mood == Mood::Error);
    CHECK_EQ(rig.snapshot().status, std::string("no experts configured"));
    CHECK(rig.requests().empty());
}

TEST(a_conversation_too_long_for_the_context_is_trimmed_or_refused_as_set) {
    // About fifty thousand tokens an exchange, by the estimate a provider's
    // model is counted with, against the ninety-six thousand of a 128k
    // context a prompt may take.
    const auto history = [] {
        std::vector<ChatMessage> out;
        for (int i = 0; i < 3; ++i) {
            out.push_back({"user", "question " + std::to_string(i) + " " + std::string(150000, 'x')});
            out.push_back({"assistant", "answer " + std::to_string(i)});
        }
        return out;
    };
    {
        Rig rig(script({reply("Fits now.")}));
        if (!rig.ready()) {
            skipped();
            return;
        }
        rig.engine().restore_history(history());
        const Turn turn = rig.ask("And now?");
        CHECK_EQ(turn.reply, std::string("Fits now."));
        CHECK_EQ(turn.actions.size(), std::size_t{1});
        if (!turn.actions.empty()) {
            CHECK_EQ(turn.actions[0].summary,
                     std::string("dropped 2 earlier exchanges to stay inside the context"));
        }
        const json messages = rig.requests().at(0)["messages"];
        CHECK_EQ(messages.size(), std::size_t{4});
        CHECK(text_of(messages[1]).rfind("question 2 ", 0) == 0);
        CHECK(rig.snapshot().context_used <= 96000);
    }
    {
        Rig rig(script({reply("Never asked.")}), [](Config& config) { config.tools.overflow = "stop"; });
        rig.engine().restore_history(history());
        const Turn turn = rig.ask("And now?");
        CHECK(turn.failed);
        CHECK(turn.reply.rfind("this conversation no longer fits: ", 0) == 0);
        CHECK(has(turn.reply, " of 128000 tokens. Raise \"Context\" in Settings, Generation, or start a new chat."));
        CHECK_EQ(rig.snapshot().status, std::string("context full"));
        CHECK(rig.requests().empty());
    }
}
