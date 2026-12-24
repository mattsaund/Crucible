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
#include "runner_stand_in.hpp"
#include "test_helpers.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>

#include "crucible/engine/engine.hpp"
#include "crucible/lab/pyenv.hpp"
#include "crucible/llm/remote_model.hpp"
#include "crucible/llm/spend.hpp"
#include "crucible/runner/ollama.hpp"
#include "crucible/util/format.hpp"
#include "crucible/util/http.hpp"
#include "crucible/util/subprocess.hpp"
#include "scripted_model.hpp"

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

#if !defined(_WIN32)   // MLX does not run there, and is not asked for
/// Crucible's own Python in the data folder in use, with
/// scripted_mlx_server.py in it for MLX.
void bring_mlx_stand_in(const std::string& python) {
    const std::filesystem::path package = lab::pyenv::root() / "stand-in" / "mlx_lm";
    write_file(package / "__init__.py", "");
    write_file(package / "server.py",
               read_file(std::filesystem::path(CRUCIBLE_SOURCE_DIR) / "tests" / "scripted_mlx_server.py"));
    write_file(lab::pyenv::python(), "#!/bin/sh\nPYTHONPATH='" + package.parent_path().string() + "' exec '" + python
                                         + "' \"$@\"\n");
    std::filesystem::permissions(lab::pyenv::python(), std::filesystem::perms::owner_all);
}
#endif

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
/// engine starts. `runtimes`, for a case that loads a model on this machine,
/// are the runtimes of whoever runs it, brought into the rig's data folder.
class Rig {
public:
    explicit Rig(const json& script, const std::function<void(Config&)>& adjust = {},
                 bool with_project = true, const std::filesystem::path& runtimes = {}) {
        const std::string python = test_python();
        if (python.empty()) {
            return;
        }
        home_ = std::make_unique<ScopedDataHome>(dir_.path() / "data");
        if (!runtimes.empty() && !bring_runtimes(runtimes)) {
            return;
        }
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

    /// How many times the engine has woken the rig.
    std::size_t wakes() const {
        const std::lock_guard<std::mutex> lock(seen_mutex_);
        return wakes_;
    }

    /// Whether a wake ever found a turn over and something still said
    /// beside it as being done.
    bool lingered() const {
        const std::lock_guard<std::mutex> lock(seen_mutex_);
        return lingered_;
    }

    /// Throw from the next wake that finds the engine as `when` says, in the
    /// middle of whatever it was doing: what llama.cpp does at a file it
    /// cannot make sense of, with no file that does it on every machine.
    /// `when` is asked on the engine's own threads, which wait for it.
    void throw_when(std::function<bool(const Snapshot&)> when) {
        const std::lock_guard<std::mutex> lock(seen_mutex_);
        throw_when_ = std::move(when);
    }

    /// Whether that has happened.
    bool threw() const {
        const std::lock_guard<std::mutex> lock(seen_mutex_);
        return !throw_when_;
    }

private:
    void woken() {
        const Snapshot                       now = state_.snapshot();
        std::function<bool(const Snapshot&)> when;
        {
            const std::lock_guard<std::mutex> lock(seen_mutex_);
            when = throw_when_;
        }
        const bool throwing = when && when(now);
        const std::lock_guard<std::mutex> lock(seen_mutex_);
        if (throwing) {
            throw_when_ = {};
            throw std::runtime_error("missing tensor");
        }
        ++wakes_;
        if (seen_.empty() || seen_.back() != now.status) {
            seen_.push_back(now.status);
        }
        const std::string doing = now.activity ? now.activity->kind + ": " + now.activity->label : std::string();
        if (doing_.empty() || doing_.back() != doing) {
            doing_.push_back(doing);
        }
        lingered_ = lingered_ || (now.activity && !now.turns.empty() && !now.turns.back().streaming);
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
    std::size_t                     wakes_    = 0;
    bool                            lingered_ = false;
    std::function<bool(const Snapshot&)> throw_when_;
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

/// So many words, which is about as many tokens to any tokenizer.
std::string so_many_words(int count) {
    std::string out;
    for (int i = 0; i < count; ++i) {
        out += "word ";
    }
    return out;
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

/// Whether `done` comes true within `seconds`, looked at every few
/// milliseconds.
bool eventually(const std::function<bool()>& done, double seconds) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
    while (!done()) {
        if (std::chrono::steady_clock::now() > until) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return true;
}

/// Whether a delegator is in memory, as the right-hand panel lists it.
bool delegating(const Snapshot& now) {
    return std::any_of(now.local_models.begin(), now.local_models.end(),
                       [](const LocalModel& model) { return model.delegator; });
}

/// Whether a model is in memory for `seat`, as the panel lists it.
bool held_for(const Snapshot& now, const std::string& seat) {
    return std::any_of(now.local_models.begin(), now.local_models.end(),
                       [&seat](const LocalModel& model) { return !model.delegator && model.seat == seat; });
}

/// Settings for a seat with a model on this machine, `file`, with a context
/// that holds the tools' instructions and a prompt beside them.
void local_seat(Config& config, const std::string& seat, const std::filesystem::path& file) {
    ModelParams& params = config.experts[seat];
    params.model        = file.string();
    params.provider.clear();
    params.n_ctx      = 8192;
    params.max_tokens = 16;
}

/// `file` under another name in `dir`, which a second seat loads as a model
/// of its own. A hard link, or a copy where the two folders are on different
/// disks, and not a symbolic link, which a seat's path is resolved through.
std::filesystem::path another_name_for(const std::filesystem::path& file, const std::filesystem::path& dir) {
    const std::filesystem::path named = dir / ("other-" + file.filename().string());
    std::error_code ec;
    std::filesystem::create_hard_link(file, named, ec);
    if (ec) {
        std::filesystem::copy_file(file, named, ec);
    }
    return named;
}

/// Whether the box's load for `seat` is over, in memory for it or failed.
bool loaded_for(const Snapshot& now, const std::string& seat) {
    return now.mood == Mood::Error || (now.resident == ExpertId(seat) && now.mood == Mood::Idle);
}

/// Settings with one seat, Writing, on a provider nobody is listening for,
/// for an engine that is never to reach it.
Config writing_on_a_provider() {
    Config             config;
    crucible::Provider nowhere;
    nowhere.id       = "scripted";
    nowhere.kind     = "openai";
    nowhere.base_url = "http://127.0.0.1:9/v1";
    config.providers.push_back(nowhere);
    Expert writing;
    writing.name  = "Writing";
    writing.blurb = "Writing, all of it";
    std::string error;
    config.roster.add(writing, error);
    config.experts["writing"].model    = "writing-model";
    config.experts["writing"].provider = "scripted";
    config.resolve_models();
    return config;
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
    const Turn turn = rig.ask("What is the code word?");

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

TEST(a_reply_that_writes_out_the_file_it_asked_for_is_stopped_and_given_it) {
    // Phi 4 Mini wrote the file out after its READ, and then again, until its
    // time ran out. A short one: what it made up is off the turn as well.
    std::string made_up = "Let me look.\nREAD: notes.txt\n1\tThe code word is MAUVE.\n";
    for (int line = 2; line < 400; ++line) {
        made_up += std::to_string(line) + "\tAnd line " + std::to_string(line) + " says something else.\n";
    }
    Rig rig(script({reply(made_up), reply("It is PERIWINKLE.")}));
    if (!rig.ready()) {
        skipped();
        return;
    }
    write_file(rig.project() / "notes.txt", "The code word is PERIWINKLE.\n");
    const Turn turn = rig.ask("What is the code word?");
    CHECK_EQ(turn.reply, std::string("Let me look.\n\nIt is PERIWINKLE."));
    CHECK(!turn.canceled);
    CHECK(!turn.failed);
    CHECK_EQ(turn.actions.size(), std::size_t{1});

    const std::vector<json> requests = rig.requests();
    CHECK_EQ(requests.size(), std::size_t{2});
    const json& second = requests.at(1)["messages"];
    CHECK_EQ(text_of(second[2]), std::string("Let me look.\nREAD: notes.txt"));
    CHECK(has(text_of(second[3]), "The code word is PERIWINKLE."));
}

TEST(a_file_the_prompt_names_is_read_before_the_expert_is_asked) {
    Rig rig(script({reply("It is PERIWINKLE.")}));
    if (!rig.ready()) {
        skipped();
        return;
    }
    write_file(rig.project() / "notes.txt", "The code word is PERIWINKLE.\n");
    const Turn turn = rig.ask("What is the code word in notes.txt?");
    CHECK_EQ(turn.reply, std::string("It is PERIWINKLE."));
    CHECK_EQ(turn.actions.size(), std::size_t{1});
    if (!turn.actions.empty()) {
        CHECK(turn.actions[0].summary.rfind("read notes.txt", 0) == 0);
    }
    const std::vector<json> requests = rig.requests();
    CHECK_EQ(requests.size(), std::size_t{1});
    const json& messages = requests.at(0)["messages"];
    CHECK_EQ(messages.size(), std::size_t{4});
    CHECK_EQ(text_of(messages[1]), std::string("What is the code word in notes.txt?"));
    CHECK_EQ(text_of(messages[2]), std::string("READ: notes.txt"));
    CHECK(has(text_of(messages[3]), "The code word is PERIWINKLE."));
}

TEST(a_turn_runs_the_line_a_model_wrote_inside_its_own_tags) {
    // As flint wrote it: every turn of a build ended here with nothing read.
    // Then with the tags on lines of their own, where the closing one was
    // taken for part of the file's name, and two in a reply.
    Rig rig(script({reply("Let me look.\n\n<tool_call>READ: notes.txt</arg_value>"), reply("It is PERIWINKLE."),
                    reply("<tool_call>\nREAD: notes.txt</tool_call>"), reply("Still PERIWINKLE."),
                    reply("<tool_call>READ: notes.txt</arg_value>\n<tool_call>LIST: .</arg_value>"), reply("PERIWINKLE."),
                    reply("READ: notes.txt\n<tool_call>LIST: .</arg_value>"), reply("As it was."),
                    json{{"reasoning", "I will read it.\n<tool_call>READ: notes.txt</arg_value>"}, {"content", ""}},
                    reply("Thought of.")}));
    if (!rig.ready()) {
        skipped();
        return;
    }
    write_file(rig.project() / "notes.txt", "The code word is PERIWINKLE.\n");
    const auto read = [&rig](const std::string& said) {
        const Turn turn = rig.ask("What is the code word in my notes?");
        CHECK_EQ(turn.reply, said);
        CHECK_EQ(turn.actions.size(), std::size_t{1});
        CHECK(!turn.actions.empty() && has(turn.actions[0].summary, "read notes.txt"));
        const std::string result = text_of(rig.requests().back()["messages"].back());
        CHECK(has(result, "The code word is PERIWINKLE."));
        return result;
    };
    CHECK(!has(read("Let me look.\n\nIt is PERIWINKLE."), "was not run"));
    CHECK(!has(read("Still PERIWINKLE."), "was not run"));
    CHECK(has(read("PERIWINKLE."), "\"LIST: .\" after it was not run"));
    // A line before the tags is the first call.
    read("As it was.");
    // At the end of the thinking, with nothing said.
    read("Thought of.");
}

TEST(a_turn_is_not_run_the_same_call_again_and_a_second_time_answers_with_no_tools_offered) {
    Rig rig(script({reply("READ: notes.txt"), reply("READ: notes.txt"), reply("READ: notes.txt"),
                    reply("Done.")}));
    if (!rig.ready()) {
        skipped();
        return;
    }
    write_file(rig.project() / "notes.txt", "one line\n");
    const Turn turn = rig.ask("Read the notes.");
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
    // The file it names, read first, and the edit.
    CHECK_EQ(turn.actions.size(), std::size_t{2});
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
    const Turn failed = rig.ask("Hello.", "programming");
    CHECK(failed.failed);
    CHECK(has(failed.reply, "the scripted server fell over"));
    CHECK(has(failed.reply, "Scripted is having trouble (HTTP 500)"));
    CHECK(rig.snapshot().mood == Mood::Error);
    CHECK(!rig.snapshot().linked.has_value());

    const Turn next = rig.ask("Hello again.");
    CHECK_EQ(next.reply, std::string("Fine now."));
    CHECK_EQ(rig.requests().at(1)["messages"].size(), std::size_t{2});
}

TEST(a_provider_that_fails_hands_a_prompt_sent_to_nobody_by_name_to_the_next_expert) {
    Rig rig(script({json{{"status", 500}, {"error", "the scripted server fell over"}},
                    reply("Fine now.")}));
    if (!rig.ready()) {
        skipped();
        return;
    }
    const Turn turn = rig.ask("Hello.");
    CHECK(!turn.failed);
    CHECK_EQ(turn.reply, std::string("Fine now."));
    CHECK_EQ(turn.actions.size(), std::size_t{1});
    if (!turn.actions.empty()) {
        CHECK(has(turn.actions[0].summary, " could not answer, so "));
        CHECK(has(turn.actions[0].body, "the scripted server fell over"));
    }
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
    remote::Hub::LocalServer served;
    served.base_url       = server.url() + "/v1";
    served.model          = folder;
    served.context_tokens = 4096;
    ChatModel* model      = hub.local_server(served);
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

TEST(a_model_on_another_runtime_is_offered_tools_as_its_template_writes_them) {
    const std::string python = test_python();
    if (python.empty()) {
        skipped();
        return;
    }
    TempDir dir;
    const std::filesystem::path folder = dir.path() / "Qwen";
    write_file(folder / "config.json", "{}");
    write_file(folder / "chat_template.jinja", kToolTemplate);
    const json     refused{{"status", 400}, {"error", "This model does not support tools"}};
    ScriptedServer server(
        dir.path(),
        script({json{{"reasoning", "\n\n"},
                     {"content", "\n\nHere it is."},
                     {"calls", json::array({json{{"name", "write_file"}, {"arguments", {{"path", "a"}, {"content", "b"}}}}})},
                     {"pieces", 7},
                     {"finish", "tool_calls"}},
                json{{"status", 400}, {"error", "a function cannot be asked for by name"}}, reply("One."), reply("Two."),
                json{{"status", 400}, {"error", "Prompt length 9000 exceeds the available context size of 4096 tokens "
                                                "(this model's maximum context length)"}},
                json{{"status", 400}, {"error", "the chat template refuses a tool result with no call before it"}}, refused}),
        python);
    if (!server.ok()) {
        skipped();
        return;
    }
    remote::Hub              hub;
    remote::Hub::LocalServer served;
    served.base_url       = server.url() + "/v1";
    served.model          = folder;
    served.context_tokens = 4096;
    served.tools          = true;
    ChatModel* model      = hub.local_server(served);
    CHECK(model->speaks_tools());

    OpenChat open;
    open.messages          = json::array({json{{"role", "user"}, {"content", "Make a file"}}});
    open.tools_text        = R"([{"type":"function","function":{"name":"write_file","parameters":{"type":"object","properties":{}}}}])";
    open.params.max_tokens = -1;
    std::string  shown;
    std::string  thought;
    std::string  written;
    int          named = 0;
    OpenChatSink sink;
    sink.on_delta = [&](const OpenChatDelta& delta) {
        shown += delta.content;
        thought += delta.reasoning;
        written += delta.tool.arguments;
        named += delta.tool.name == "write_file" ? 1 : 0;
    };
    // The calls come back whole, and as they were written on the way. The
    // blank lines around thinking there was none of are nobody's.
    OpenChatResult result = model->open_chat(open, sink);
    CHECK_EQ(result.error, std::string());
    CHECK_EQ(shown, std::string("Here it is."));
    CHECK_EQ(thought, std::string());
    CHECK_EQ(named, 1);
    CHECK_EQ(result.calls.size(), std::size_t{1});
    if (!result.calls.empty()) {
        CHECK_EQ(result.calls[0].id, std::string("call_0"));
        CHECK_EQ(result.calls[0].name, std::string("write_file"));
        CHECK_EQ(result.calls[0].arguments, written);
        CHECK_EQ(json::parse(written), json({{"path", "a"}, {"content", "b"}}));
    }

    // A server that will not have a tool named is asked again without, and
    // not that way again.
    open.must_call = "write_file";
    CHECK_EQ(model->open_chat(open, sink).error, std::string());
    CHECK_EQ(model->open_chat(open, sink).error, std::string());
    CHECK_EQ(shown, std::string("Here it is.One.Two."));
    const std::vector<json> asked = server.requests();
    CHECK_EQ(asked.size(), std::size_t{4});
    if (asked.size() == 4) {
        CHECK(asked[1]["tool_choice"].is_object());
        CHECK_EQ(asked[2]["tool_choice"], json("auto"));
        CHECK_EQ(asked[3]["tool_choice"], json("auto"));
    }

    // Too long for the context is that, and no reason to ask in words. One
    // that says it takes no tools is.
    result = model->open_chat(open, sink);
    CHECK_EQ(result.too_long, 9000);
    CHECK(!result.refused);
    CHECK(model->speaks_tools());
    // Turned down for what was said, it is asked in words this once.
    result = model->open_chat(open, sink);
    CHECK(result.refused);
    CHECK(model->speaks_tools());
    result = model->open_chat(open, sink);
    CHECK_EQ(result.too_long, 0);
    CHECK(result.refused);
    CHECK(has(result.error, "does not support tools"));
    CHECK(!model->speaks_tools());
    CHECK(model->open_chat(open, sink).refused);
    CHECK_EQ(server.requests().size(), std::size_t{7});

    // Nor are any offered to a model whose template has no words for them, or
    // by a runtime that does not read its calls.
    write_file(dir.path() / "Plain" / "config.json", "{}");
    write_file(dir.path() / "Plain" / "chat_template.jinja", kQwenTemplate);
    served.model = dir.path() / "Plain";
    CHECK(!hub.local_server(served)->speaks_tools());
    write_file(dir.path() / "Other" / "config.json", "{}");
    write_file(dir.path() / "Other" / "chat_template.jinja", kToolTemplate);
    served.model = dir.path() / "Other";
    served.tools = false;
    CHECK(!hub.local_server(served)->speaks_tools());

    // One that reads a message as a list of parts alone, as those in LiteRT's
    // files do, says it by what it writes: with tools, and without.
    std::string parts = kToolTemplate;
    const std::string plain_text = "{{- message.content }}";
    CHECK(has(parts, plain_text));
    parts.replace(parts.find(plain_text), plain_text.size(),
                  "{%- for item in message.content %}{%- if item['type'] == 'text' %}{{- item['text'] }}{%- endif %}{%- endfor %}");
    CHECK(detail::speaks_tools(kToolTemplate));
    CHECK(detail::speaks_tools(parts));
    const std::string calls = "message.tool_calls or []";
    CHECK(has(parts, calls));
    parts.replace(parts.find(calls), calls.size(), "[]");
    CHECK(!detail::speaks_tools(parts));
    CHECK(!detail::speaks_tools(kQwenTemplate));
    CHECK(!detail::speaks_tools(""));
}

TEST(what_a_server_here_counts_puts_the_estimate_of_a_prompt_right) {
    const std::string python = test_python();
    if (python.empty()) {
        skipped();
        return;
    }
    TempDir        dir;
    ScriptedServer server(dir.path(),
                          script({json{{"content", "One."}, {"prompt", 1500}}, json{{"content", "Two."}, {"prompt", 12}},
                                  json{{"content", "Three."}, {"prompt", 1200}}}),
                          python);
    if (!server.ok()) {
        skipped();
        return;
    }
    const std::filesystem::path folder = dir.path() / "Qwen";
    write_file(folder / "config.json", "{}");
    write_file(folder / "chat_template.jinja", kToolTemplate);
    remote::Hub              hub;
    remote::Hub::LocalServer served;
    served.base_url       = server.url() + "/v1";
    served.model          = folder;
    served.context_tokens = 4096;
    served.tools          = true;
    ChatModel* model      = hub.local_server(served);

    // About a token a word to begin with: a thousand of what was said, and as
    // many of the tools.
    const std::vector<ChatMessage> words{{"user", so_many_words(900)}};
    const int                      guess = model->prompt_tokens(words);
    CHECK(guess > 1000 && guess < 1050);
    OpenChat open;
    open.messages   = json::array({json{{"role", "user"}, {"content", words[0].content}}});
    open.tools_text = R"([{"type":"function","function":{"name":"look","description":")" + so_many_words(860)
                    + R"(","parameters":{"type":"object","properties":{}}}}])";
    // By its own count both came to 1,500. Next time it counts only what it
    // had not read before, which says nothing.
    CHECK_EQ(model->open_chat(open, {}).error, std::string());
    const int put_right = model->prompt_tokens(words);
    CHECK(put_right > 730 && put_right < 790);
    CHECK_EQ(model->open_chat(open, {}).error, std::string());
    CHECK_EQ(model->prompt_tokens(words), put_right);
    // Asked in words, it is the same.
    CHECK_EQ(model->chat(ChatRequest{words, open.params, {}, {}, false}, {}).error, std::string());
    CHECK_EQ(model->prompt_tokens(words), 1200);
}

TEST(a_prompt_a_server_turns_down_is_at_least_as_long_as_it_says) {
    const std::string python = test_python();
    if (python.empty()) {
        skipped();
        return;
    }
    // In llama.cpp's words, in SmaLLM's, which give no number, and in vLLM's,
    // which give the first that is too many. Half the context by our estimate,
    // and then as much as the refusal says.
    TempDir        dir;
    ScriptedServer server(
        dir.path(),
        script({json{{"status", 400}, {"error", "request (3000 tokens) exceeds the available context size (2048 tokens)"}},
                json{{"status", 400}, {"error", "the prompt does not fit in the context window"}},
                json{{"status", 400}, {"error", "This model's maximum context length is 2048 tokens. However, your prompt "
                                                "contains at least 2049 input tokens"}},
                json{{"content", "Read."}, {"prompt", 1100}}, json{{"content", "\n\n    Set in."}, {"prompt", 30}}}),
        python);
    if (!server.ok()) {
        skipped();
        return;
    }
    const std::filesystem::path folder = dir.path() / "Qwen";
    write_file(folder / "config.json", "{}");
    write_file(folder / "chat_template.jinja", kToolTemplate);
    remote::Hub              hub;
    remote::Hub::LocalServer served;
    served.base_url       = server.url() + "/v1";
    served.model          = folder;
    served.context_tokens = 2048;
    ChatModel*                     model = hub.local_server(served);
    const std::vector<ChatMessage> words{{"user", so_many_words(900)}};
    ModelParams                    params;
    params.max_tokens = -1;
    std::string shown;
    ChatSink    sink;
    sink.on_text = [&shown](std::string_view text) { shown += text; };
    const auto asked = [&] { return model->chat(ChatRequest{words, params, {}, {}, false}, sink); };

    ChatResult refused = asked();
    CHECK_EQ(refused.too_long, 3000);
    CHECK(has(refused.error, "exceeds the available context size"));
    CHECK_EQ(model->prompt_tokens(words), 3000);
    // What was learned before is the better guess where nothing is said.
    CHECK_EQ(asked().too_long, 3000);
    CHECK_EQ(asked().too_long, 3000);
    CHECK_EQ(asked().error, std::string());
    CHECK_EQ(model->prompt_tokens(words), 1100);
    // The blank lines before an answer are nobody's, and what its first line
    // is set in by is its own. A short prompt is mostly the template's.
    const std::vector<ChatMessage> hello{{"user", "Hello"}};
    CHECK_EQ(model->chat(ChatRequest{hello, params, {}, {}, false}, sink).error, std::string());
    CHECK_EQ(shown, std::string("Read.    Set in."));
    CHECK_EQ(model->prompt_tokens(words), 1100);
}

TEST(a_reply_that_comes_to_the_end_of_the_context_is_cut_short_and_not_an_error) {
    const std::string python = test_python();
    if (python.empty()) {
        skipped();
        return;
    }
    // mistral.rs says it as an error, one token over, and of a call it was
    // writing shows nothing. A prompt that did not fit is over by any number.
    const char* over = "Sequence 3 with 4097 tokens exceeds the total KV cache capacity of 4096 tokens.";
    TempDir        dir;
    ScriptedServer server(dir.path(),
                          script({json{{"content", "One, two, thr"}, {"error", over}}, json{{"error", over}},
                                  json{{"error", "Sequence 4 with 4599 tokens exceeds the total KV cache capacity of "
                                                 "4096 tokens."}},
                                  json{{"content", "I will look."},
                                       {"error", R"(llama-server returned invalid tool call arguments for "look": unexpected end of JSON input)"}},
                                  json{{"status", 500},
                                       {"error", R"(llama-server returned invalid tool call arguments for "look": unexpected end of JSON input)"}},
                                  json{{"error", R"(llama-server returned invalid tool call arguments for "look": invalid character 'a')"}}}),
                          python);
    if (!server.ok()) {
        skipped();
        return;
    }
    const std::filesystem::path folder = dir.path() / "Qwen";
    write_file(folder / "config.json", "{}");
    write_file(folder / "chat_template.jinja", kToolTemplate);
    remote::Hub              hub;
    remote::Hub::LocalServer served;
    served.base_url       = server.url() + "/v1";
    served.model          = folder;
    served.context_tokens = 4096;
    served.tools          = true;
    ChatModel* model      = hub.local_server(served);

    OpenChat open;
    open.messages          = json::array({json{{"role", "user"}, {"content", "Count to 5000"}}});
    open.tools_text        = R"([{"type":"function","function":{"name":"look","parameters":{"type":"object","properties":{}}}}])";
    open.params.max_tokens = -1;
    std::string  shown;
    OpenChatSink sink;
    sink.on_delta = [&](const OpenChatDelta& delta) { shown += delta.content; };
    for (const char* wrote : {"One, two, thr", ""}) {
        shown.clear();
        const OpenChatResult cut = model->open_chat(open, sink);
        CHECK_EQ(cut.error, std::string());
        CHECK_EQ(shown, std::string(wrote));
        CHECK(cut.stats.hit_limit);
        CHECK(!cut.refused);
        CHECK_EQ(cut.too_long, 0);
        // It had the whole of the context, which is how the turn knows which
        // setting to name.
        CHECK_EQ(cut.stats.prompt_tokens + cut.stats.output_tokens, 4096);
    }
    const OpenChatResult refused = model->open_chat(open, sink);
    CHECK_EQ(refused.too_long, 4599);
    CHECK(!refused.stats.hit_limit);

    // Ollama says it of a call that was cut off, by the longest reply here:
    // in the stream, or as its status when nothing was said before the call.
    open.params.max_tokens = 300;
    for (const char* wrote : {"I will look.", ""}) {
        shown.clear();
        const OpenChatResult half = model->open_chat(open, sink);
        CHECK_EQ(half.error, std::string());
        CHECK_EQ(shown, std::string(wrote));
        CHECK(half.stats.hit_limit);
        CHECK(!half.refused);
        CHECK_EQ(half.stats.output_tokens, 300);
        CHECK_EQ(half.calls.size(), std::size_t{1});
        CHECK(!half.calls.empty() && half.calls[0].name == "look" && half.calls[0].arguments == "{");
    }
    // One that is wrong is still an error.
    CHECK(has(model->open_chat(open, sink).error, "invalid character"));
}

TEST(a_model_that_ollama_is_told_of_stays_as_it_was) {
    // Ollama gives every file it is told of the date of now, through the link
    // to it in its store. That is somebody's model, and its date is how it is
    // known that all of it need not be read again for its hash.
    const std::string python = test_python();
    if (python.empty()) {
        skipped();
        return;
    }
    TempDir                     dir;
    const std::filesystem::path store = dir.path() / "store";
    const std::filesystem::path model = dir.path() / "models" / "tiny.gguf";
    write_file(model, "GGUF one");
    std::filesystem::last_write_time(model, std::filesystem::last_write_time(model) - std::chrono::hours(48));
    const auto dated = std::filesystem::last_write_time(model);
    json       told  = script({});
    told["store"]    = store.generic_string();
    ScriptedServer server(dir.path(), told, python);
    if (!server.ok()) {
        skipped();
        return;
    }
    std::string error;
    CHECK(runner::ollama::tell_of(server.url(), store, model, "crucible", {}, error));
    CHECK_EQ(error, std::string());
    CHECK(std::filesystem::last_write_time(model) == dated);
    const std::string digest = runner::ollama::detail::digest_of(model, store, {});
    CHECK_EQ(digest.size(), std::size_t{64});
    write_file(model, "GGUF two");
    std::filesystem::last_write_time(model, dated);
    CHECK_EQ(runner::ollama::detail::digest_of(model, store, {}), digest);   // not read again
    std::filesystem::last_write_time(model, dated + std::chrono::hours(1));
    CHECK(runner::ollama::detail::digest_of(model, store, {}) != digest);
    const std::vector<json> asked = server.log();
    CHECK_EQ(asked.size(), std::size_t{1});
    CHECK_EQ(asked.at(0).at("create"),
             (json{{"model", "crucible"}, {"files", {{"tiny.gguf", "sha256:" + digest}}}, {"stream", false}}));

    // One it may not touch, which here is one that is not in its store.
    told["store"] = (dir.path() / "elsewhere").generic_string();
    const std::filesystem::path other = dir.path() / "other";
    std::filesystem::create_directories(other);
    ScriptedServer refuses(other, told, python);
    CHECK(!runner::ollama::tell_of(refuses.url(), store, model, "crucible", {}, error));
    CHECK_EQ(error, std::string("Ollama would not take tiny.gguf: it has to set the file's date, and is not allowed to"));
}

TEST(a_server_that_would_drop_the_start_of_a_prompt_is_asked_how_long_it_is_first) {
    const std::string python = test_python();
    if (python.empty()) {
        skipped();
        return;
    }
    TempDir dir;
    json    told     = script({reply("One."), reply("Two."), reply("Three."), reply("Four.")});
    told["counts"]   = {1000, 4000, 1000, 4090, -1};
    ScriptedServer server(dir.path(), told, python);
    if (!server.ok()) {
        skipped();
        return;
    }
    const std::filesystem::path folder = dir.path() / "Qwen";
    write_file(folder / "config.json", "{}");
    write_file(folder / "chat_template.jinja", kToolTemplate);
    remote::Hub              hub;
    remote::Hub::LocalServer served;
    served.base_url       = server.url() + "/v1";
    served.model          = folder;
    served.context_tokens = 4096;
    served.tools          = true;
    served.counts         = "/api/extra/tokencount";
    ChatModel* model      = hub.local_server(served);

    OpenChat open;
    open.messages   = json::array({json{{"role", "user"}, {"content", "Hello"}}});
    open.tools_text = R"([{"type":"function","function":{"name":"look","parameters":{"type":"object","properties":{}}}}])";
    std::string  shown;
    OpenChatSink sink;
    sink.on_delta = [&](const OpenChatDelta& delta) { shown += delta.content; };

    // The rest of the context is what a reply may take, whether or not a
    // longest reply is set, and a shorter one that is set stays.
    open.params.max_tokens = -1;
    CHECK_EQ(model->open_chat(open, sink).error, std::string());
    open.params.max_tokens = 500;
    CHECK_EQ(model->open_chat(open, sink).error, std::string());
    CHECK_EQ(model->open_chat(open, sink).error, std::string());
    std::vector<json> asked = server.requests();
    CHECK_EQ(asked.size(), std::size_t{3});
    if (asked.size() == 3) {
        CHECK_EQ(asked[0]["max_tokens"], json(3088));
        CHECK_EQ(asked[1]["max_tokens"], json(88));
        CHECK_EQ(asked[2]["max_tokens"], json(500));
    }

    // With none left it is not asked at all, and the length said is the real
    // one. A server that will not say is asked as it was before.
    const OpenChatResult over = model->open_chat(open, sink);
    CHECK_EQ(over.too_long, 4090);
    CHECK(!over.refused);
    CHECK_EQ(over.error, std::string("This model's context is 4096 tokens, and the request is 4090"));
    CHECK_EQ(server.requests().size(), std::size_t{3});
    CHECK_EQ(model->open_chat(open, sink).error, std::string());
    asked = server.requests();
    CHECK_EQ(asked.size(), std::size_t{4});
    if (asked.size() == 4) {
        CHECK_EQ(asked[3]["max_tokens"], json(500));
    }
    CHECK_EQ(shown, std::string("One.Two.Three.Four."));

    // What it counts is the whole of the request, tools and all.
    std::size_t counted = 0;
    for (const json& entry : server.log()) {
        if (entry.contains("count")) {
            ++counted;
            CHECK_EQ(entry["path"], json("/api/extra/tokencount"));
            CHECK(entry["count"].contains("messages") && entry["count"].contains("tools"));
        }
    }
    CHECK_EQ(counted, std::size_t{5});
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

TEST(an_answer_stays_on_screen_while_its_work_is_looked_at_again) {
    // The check before a prompt that asked for work ends: the expert reads
    // its file once more, and says that it is done. Its answer came off the
    // screen for that look, and the turn ended "stopped without answering".
    Rig rig(script({reply("WRITE: out.txt\n```\nhello\n```"), reply("Written, with hello in it."),
                    reply("READ: out.txt"), reply("DONE"), reply("(not asked)")}),
            [](Config& config) { config.tools.auto_edits = true; });
    if (!rig.ready()) {
        skipped();
        return;
    }
    bool       answered = false;
    bool       gone     = false;
    const Turn turn     = rig.ask("Write hello to out.txt.", std::nullopt, {}, [&](const Snapshot& now) {
        if (now.turns.empty()) {
            return;
        }
        const bool there = now.turns.back().reply == "Written, with hello in it.";
        gone             = gone || (answered && !there);
        answered         = answered || there;
    });
    CHECK(answered);
    CHECK(!gone);
    CHECK_EQ(turn.reply, std::string("Written, with hello in it."));
    CHECK_EQ(turn.actions.size(), std::size_t{2});
    CHECK_EQ(rig.requests().size(), std::size_t{4});
}

TEST(stopping_the_check_of_finished_work_keeps_its_answer) {
    Rig rig(script({reply("WRITE: out.txt\n```\nhello\n```"), reply("Written."),
                    json{{"content", "All of it is there. DONE"}, {"pieces", 8}, {"pause", 0.3}}, reply("Fine.")}),
            [](Config& config) { config.tools.auto_edits = true; });
    if (!rig.ready()) {
        skipped();
        return;
    }
    bool       stopped = false;
    const Turn turn    = rig.ask("Write hello to out.txt.", std::nullopt, {}, [&](const Snapshot& now) {
        if (!stopped && now.activity && now.activity->label == "Checking the work") {
            stopped = true;
            rig.engine().cancel();
        }
    });
    CHECK(stopped);
    CHECK(!turn.canceled);
    CHECK(!turn.failed);
    CHECK_EQ(turn.reply, std::string("Written."));
    CHECK_EQ(rig.snapshot().status, std::string());
    // And the next prompt goes to an expert that knows what it answered.
    rig.ask("Thanks.");
    const json sent = rig.requests().back()["messages"];
    CHECK_EQ(sent.size(), std::size_t{4});
    CHECK(sent.size() == 4 && has(sent[2]["content"].get<std::string>(), "Written."));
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

TEST(what_a_round_was_doing_goes_with_the_round_and_nothing_outlives_the_turn) {
    // A round that only thought is asked again to say something. Its
    // "Thinking" was said into the next round's wait, since nothing took it
    // back when the round was over.
    Rig rig(script({json{{"reasoning", "Let me think about it."}}, reply("Paris.")}));
    if (!rig.ready()) {
        skipped();
        return;
    }
    const Turn turn = rig.ask("What is the capital of France?");
    CHECK_EQ(turn.reply, std::string("Paris."));
    const std::vector<std::string> doing   = rig.doings();
    const auto                     thought = std::find(doing.begin(), doing.end(), "think: Thinking");
    CHECK(thought != doing.end());
    CHECK(thought != doing.end() && thought + 1 != doing.end() && (thought + 1)->empty());
    CHECK(in_order(doing, {"think: Thinking", "", "read: Waiting", ""}));
    CHECK(!rig.lingered());
}

TEST(a_check_said_past_its_round_is_over_with_the_turn) {
    // The check before a prompt that asked for work ends is a round nobody
    // sees, and what it says stays past it, as the next step being chosen
    // does. The turn ending on it took nothing back, and a finished turn was
    // still "Checking the work".
    Rig rig(script({reply("WRITE: out.txt\n```\nhello\n```"), reply("Written."), reply("DONE")}),
            [](Config& config) { config.tools.auto_edits = true; });
    if (!rig.ready()) {
        skipped();
        return;
    }
    const Turn turn = rig.ask("Write hello to out.txt.");
    CHECK(!turn.failed);
    CHECK_EQ(read_file(rig.project() / "out.txt"), std::string("hello\n"));
    CHECK(in_order(rig.doings(), {"write: Saving", "", "check: Checking the work", ""}));
    CHECK(!rig.lingered());
}

TEST(a_prompt_sent_to_one_expert_with_no_python_to_answer_it_leaves_the_seat_dark) {
    // Crucible's Python is not there, so nothing answers. The seat the prompt
    // was sent to is lit at once, and it stayed lit until the next prompt,
    // since the turn failed without letting go of it.
    TempDir              dir;
    const ScopedDataHome home(dir.path() / "data");
    const ScopedPython   none("");
    const Config         config = writing_on_a_provider();
    AppState             state;
    Engine               engine(config, state, {});
    std::filesystem::create_directories(dir.path() / "project");
    engine.set_project(dir.path() / "project");
    engine.start();
    engine.submit("Who is this?", ExpertId("writing"));
    CHECK(eventually([&] {
        const Snapshot now = state.snapshot();
        return !now.turns.empty() && !now.turns.back().streaming && !engine.is_busy();
    }, 20.0));
    const Snapshot after = state.snapshot();
    CHECK(!after.turns.empty() && after.turns.back().failed);
    CHECK(!after.turns.empty() && has(after.turns.back().reply, "Python"));
    CHECK(!after.linked.has_value());
    CHECK(seat_of(after, "writing").phase == SeatPhase::Dormant);
    engine.stop();
}

TEST(an_expert_picked_as_the_engine_starts_waits_for_the_host_its_models_live_in) {
    // The page says which expert the box is set to the moment it opens,
    // which can be before the engine's worker has made the host its models
    // live in. The choice was acted on at once, and read a host that was not
    // there yet. A race, so asked for thirty times over.
    TempDir              dir;
    const ScopedDataHome home(dir.path() / "data");
    const Config         config = writing_on_a_provider();
    for (int round = 0; round < 30; ++round) {
        AppState state;
        Engine   engine(config, state, {});
        engine.start();
        engine.choose(ExpertId("writing"), true);
        CHECK(eventually([&state] { return state.snapshot().roster->find("writing").has_value(); }, 10.0));
        engine.stop();
    }
}

TEST(an_mlx_delegator_routes_the_turn_from_a_helper_of_its_own) {
    // The delegator is an MLX folder. Its helper is started for the first
    // prompt and asked to format and score as a GGUF delegator is, and its
    // scores decide. The stand-in (tests/scripted_delegator.py) likes Writing
    // best, where the words alone would say Programming, and likes answering.
    TempDir models;
    const std::filesystem::path folder = models.path() / "Tiny-MLX";
    write_file(folder / "config.json", "{\"quantization\": {\"group_size\": 64, \"bits\": 4}}");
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

namespace {

/// The prompts an MLX delegator's stand-in was asked to score, in order.
std::vector<std::string> scored_prompts(const std::filesystem::path& folder) {
    std::vector<std::string> prompts;
    std::ifstream            requests(folder / "requests.jsonl");
    for (std::string line; std::getline(requests, line);) {
        const json one = json::parse(line, nullptr, false);
        if (one.is_object() && one.value("method", "") == "score") {
            prompts.push_back(one.value("prompt", ""));
        }
    }
    return prompts;
}

/// `folder` as the delegator, and a worked question for each seat, which a
/// question being routed is shown and a step being handed on is not.
std::function<void(Config&)> delegated_to(const std::filesystem::path& folder) {
    return [folder](Config& config) {
        config.router.model = folder.string();
        for (const char* seat : {"programming", "writing"}) {
            Expert worked   = config.roster.at(*config.roster.find(seat));
            worked.examples = {"A question for " + worked.name};
            config.roster.update(seat, worked);
        }
    };
}

}  // namespace

TEST(the_delegator_reads_the_roster_before_there_is_a_prompt_to_route) {
    // Read cold it was most of the first route: 2.1 of 2.4 s on a processor.
    TempDir                     models;
    const std::filesystem::path folder = models.path() / "Tiny-MLX";
    write_file(folder / "config.json", "{\"quantization\": {\"group_size\": 64, \"bits\": 4}}");
    write_file(folder / "model.safetensors", "weights");
    write_file(folder / "scripted.json", json{{"scores", {{"Writing", -0.1}}}, {"otherwise", -6.0}}.dump());
    const ScopedMlxStandIn stand_in;
    Rig rig(script({reply("A loop repeats a block."), reply("Again.")}), delegated_to(folder));
    if (!rig.ready()) {
        skipped();
        return;
    }
    const auto scores = [&folder] { return scored_prompts(folder).size(); };
    // The box is set to the delegator, which loads and has no prompt yet. It
    // reads its three questions of no content for the two seats in both
    // orders, as a question is routed and as a step handed on is.
    rig.engine().choose(std::nullopt, true);
    CHECK(eventually([&] { return scores() == 12; }, 30.0));
    CHECK(rig.snapshot().turns.empty());
    CHECK(!rig.engine().is_busy());

    // The first prompt is then one score an order, as any later one is, and
    // there is nothing to read again after it.
    const Turn turn = rig.ask("How do I write a python loop?");
    CHECK(turn.route && turn.route->expert == "writing" && turn.route->source == RouteSource::Model);
    const std::vector<std::string> first = scored_prompts(folder);
    CHECK_EQ(first.size(), std::size_t{14});
    CHECK(first.size() == 14 && has(first[12], "python loop") && has(first[13], "python loop"));
    rig.ask("And a while loop?");
    CHECK_EQ(scores(), std::size_t{16});

    // A roster that says something else is another one to read.
    Config changed = rig.engine().config();
    Expert writing = changed.roster.at(*changed.roster.find("writing"));
    writing.blurb  = "Letters and speeches";
    changed.roster.update("writing", writing);
    rig.engine().apply_config(changed);
    CHECK(eventually([&] { return scores() == 28; }, 30.0));
    CHECK(has(scored_prompts(folder).back(), "Letters and speeches"));

    // Let go for an expert picked in the box and then asked for again, its
    // helper is a new one that has read nothing. It reads each of the four
    // once, for what it leans to is known.
    rig.engine().choose(ExpertId("writing"), true);
    CHECK(eventually([&rig] { return !delegating(rig.snapshot()); }, 30.0));
    rig.engine().choose(std::nullopt, true);
    CHECK(eventually([&] { return scores() == 32; }, 30.0));
    CHECK(!eventually([&] { return scores() != 32; }, 0.3));
}

TEST(what_comes_while_the_delegator_reads_ahead_does_not_wait_for_all_of_it) {
    TempDir                     models;
    const std::filesystem::path folder = models.path() / "Tiny-MLX";
    write_file(folder / "config.json", "{\"quantization\": {\"group_size\": 64, \"bits\": 4}}");
    write_file(folder / "model.safetensors", "weights");
    const auto paused = [&folder](double seconds) {
        write_file(folder / "scripted.json",
                   json{{"scores", {{"Writing", -0.1}}}, {"otherwise", -6.0}, {"pause", seconds}}.dump());
        std::error_code ec;
        std::filesystem::remove(folder / "requests.jsonl", ec);
    };
    const std::filesystem::path broken = models.path() / "broken.gguf";
    write_file(broken, "no model");
    const ScopedMlxStandIn stand_in;
    const auto             scores = [&folder] { return scored_prompts(folder).size(); };
    {
        // A prompt to be routed, sent during the first score, which takes a
        // second. The route starts after that one, with nothing of the rest
        // in its way: its six for the lean, then its own two.
        paused(1.0);
        Rig rig(script({reply("A loop repeats a block.")}), delegated_to(folder));
        if (!rig.ready()) {
            skipped();
            return;
        }
        rig.engine().choose(std::nullopt, true);
        CHECK(eventually([&] { return scores() == 1; }, 30.0));
        const Turn turn = rig.ask("How do I write a python loop?");
        CHECK(turn.route && turn.route->expert == "writing");
        const std::vector<std::string> asked = scored_prompts(folder);
        const auto own = std::find_if(asked.begin(), asked.end(),
                                      [](const std::string& prompt) { return has(prompt, "python loop"); });
        CHECK_EQ(own - asked.begin(), std::ptrdiff_t{7});
        // And what was left, once it is answered: the steps' two orders.
        CHECK(eventually([&] { return scores() == 1 + 6 + 2 + 6; }, 30.0));
    }
    {
        // One sent to an expert by name has no use for it, and does not wait
        // for even that to load its model, which it does under the lock a
        // score holds. This one's is no model, and it hears so at once.
        paused(8.0);
        auto closed = std::chrono::steady_clock::now();
        {
            Rig rig(script({}), [&](Config& config) {
                delegated_to(folder)(config);
                local_seat(config, "programming", broken);
            });
            rig.engine().choose(std::nullopt, true);
            CHECK(eventually([&] { return scores() == 1; }, 30.0));
            const auto sent = std::chrono::steady_clock::now();
            CHECK(rig.ask("How do I write a python loop?", ExpertId("programming")).failed);
            CHECK(std::chrono::steady_clock::now() - sent < std::chrono::seconds(6));
            // The reading goes on then, behind the score given up on, which
            // the helper is still at. Closing waits for neither.
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            closed = std::chrono::steady_clock::now();
        }
        CHECK(std::chrono::steady_clock::now() - closed < std::chrono::seconds(4));
    }
    {
        // Nor does a request to the API server, whose model is loaded under
        // the same lock. Once it has its answer the reading goes on.
        paused(5.0);
        Rig rig(script({}), [&](Config& config) {
            delegated_to(folder)(config);
            config.server.enabled = true;
            config.server.port    = 0;
            config.server.model   = broken.string();
        });
        rig.engine().choose(std::nullopt, true);
        CHECK(eventually([&] { return scores() == 1; }, 30.0));
        util::http::Request request;
        request.method = "POST";
        request.url    = "http://127.0.0.1:" + std::to_string(rig.engine().server_status().port)
                    + "/v1/chat/completions";
        request.body   = json{{"model", "broken.gguf"},
                              {"messages", json::array({json{{"role", "user"}, {"content", "Hello"}}})}}.dump();
        request.headers.push_back({"Content-Type", "application/json"});
        request.timeout_seconds = 60;
        const auto                 sent     = std::chrono::steady_clock::now();
        const util::http::Response answered = util::http::send(request);
        CHECK(std::chrono::steady_clock::now() - sent < std::chrono::seconds(4));
        CHECK_EQ(answered.status, 503);
        CHECK(has(answered.body, "did not load"));
        CHECK(eventually([&] { return scores() == 1 + 12; }, 30.0));
    }
    {
        // Nor does closing.
        paused(8.0);
        auto closed = std::chrono::steady_clock::now();
        {
            Rig rig(script({}), delegated_to(folder));
            rig.engine().choose(std::nullopt, true);
            CHECK(eventually([&] { return scores() == 1; }, 30.0));
            closed = std::chrono::steady_clock::now();
        }
        CHECK(std::chrono::steady_clock::now() - closed < std::chrono::seconds(4));
    }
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
            out.push_back({"user", "question " + std::to_string(i) + " " + so_many_words(45000)});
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

// ---------------------------------------------------------------------------
// Models on this machine that say what they are told to

MODEL_TEST(a_local_experts_turn_ends_where_it_writes_its_end_of_turn_out) {
    // The expert and the delegator are scripts (scripted_model.hpp) that end a
    // turn with a marker their vocabulary has no token for, and go on to ask
    // themselves the next question. BharatGPT's replies to three prompts were
    // 18,000 characters each, every one stopped by hand.
    TempDir                     made;
    const std::filesystem::path expert    = made.path() / "expert.gguf";
    const std::filesystem::path delegator = made.path() / "delegator.gguf";
    ScriptedModel               script;
    script.says          = {"Paris", ".", "<end", "_of", "_turn", ">\n", "And", " of", " Spain", "?"};
    script.chat_template = kGemma2Template;
    CHECK(script.write(expert));
    script.says = {"Capital", " of", " France", "<end", "_of", "_turn", ">", " And", " Spain"};
    CHECK(script.write(delegator));
    Rig rig(json{{"replies", json::array()}},
            [&](Config& config) {
                local_seat(config, "programming", expert);
                config.experts["programming"].n_ctx      = 2048;
                config.experts["programming"].max_tokens = 64;
                config.router.model                      = delegator.string();
            },
            /*with_project=*/false, paths::runtimes_dir());
    if (!rig.ready()) {
        skipped();
        return;
    }
    const Turn turn = rig.ask("What is the capital of France?", ExpertId("programming"));
    CHECK(!turn.failed);
    CHECK_EQ(turn.reply, std::string("Paris."));

    // What the delegator writes is a turn of its own, here a chat's name.
    rig.engine().choose(std::nullopt, false);
    rig.engine().name_session("one", {}, "Question: What is the capital of France?\nAnswer: Paris.");
    std::vector<Engine::SessionName> names;
    CHECK(eventually(
        [&] {
            for (Engine::SessionName& name : rig.engine().take_session_names()) {
                names.push_back(std::move(name));
            }
            return !names.empty();
        },
        60.0));
    CHECK(!names.empty() && names.front().name == "Capital of France");
    if (!names.empty()) {
        std::printf("      named: %s\n", names.front().name.c_str());
    }
}

MODEL_TEST(a_model_here_says_when_its_context_is_what_ran_out) {
    // A question of any length was read from wherever the context began to
    // hold it, and answered as though that were all of it. A reply that came
    // to the end of the context stopped, and nothing said why.
    TempDir                     made;
    const std::filesystem::path file = made.path() / "counting.gguf";
    ScriptedModel               counting;
    for (int i = 0; i < 60; ++i) {
        counting.says.push_back(" n" + std::to_string(i));
    }
    CHECK(counting.write(file));
    Rig rig(json{{"replies", json::array()}},
            [&](Config& config) {
                local_seat(config, "programming", file);
                config.experts["programming"].n_ctx      = 2048;
                config.experts["programming"].max_tokens = -1;
            },
            /*with_project=*/false, paths::runtimes_dir());
    if (!rig.ready()) {
        skipped();
        return;
    }
    // Its tokens are bytes, so what goes around a question can be counted.
    const Turn whole = rig.ask("Count.", ExpertId("programming"));
    CHECK(!whole.failed);
    CHECK(whole.actions.empty());
    CHECK(has(whole.reply, " n59"));
    const int around = whole.prompt_tokens;
    CHECK(around > 0 && around < 1900);

    rig.engine().restore_history({});
    const Turn cut = rig.ask(std::string(static_cast<std::size_t>(2048 - around - 20), 'x'), ExpertId("programming"));
    CHECK(!cut.failed);
    CHECK(has(cut.reply, "n5") && !has(cut.reply, "n59"));
    CHECK_EQ(cut.actions.size(), std::size_t{1});
    CHECK(!cut.actions.empty() && cut.actions[0].summary == "cut short: \"Context\" ran out");

    rig.engine().restore_history({});
    const Turn over = rig.ask(std::string(3000, 'x'), ExpertId("programming"));
    CHECK(over.failed);
    CHECK(has(over.reply, "this request does not fit: "));
    CHECK(has(over.reply, " of 2048 tokens. Raise \"Context\" in Settings, Generation."));
}

MODEL_TEST(a_seats_effort_reaches_a_model_here_whose_template_has_no_tools) {
    // A template with no way to write tools is asked in plain turns, and those
    // told a model how hard to think in a line of its instructions, which
    // gpt-oss reads and no other does. This one says which level its own
    // template was given.
    TempDir                     made;
    const std::filesystem::path file = made.path() / "level.gguf";
    CHECK(says_its_level().write(file));
    Rig rig(json{{"replies", json::array()}},
            [&](Config& config) {
                config.reasoning_effort = "max";
                for (const char* seat : {"programming", "writing"}) {
                    local_seat(config, seat, file);
                    config.experts[seat].n_ctx      = 2048;
                    config.experts[seat].max_tokens = 64;
                }
                config.experts["writing"].effort = "medium";
                config.router.model              = file.string();
            },
            /*with_project=*/false, paths::runtimes_dir());
    if (!rig.ready()) {
        skipped();
        return;
    }
    // The box's, as the nearest level the model takes, and the seat's own.
    CHECK_EQ(rig.ask("Hello", ExpertId("programming")).reply, std::string("High"));
    CHECK_EQ(rig.ask("Hello", ExpertId("writing")).reply, std::string("Medium"));

    // What the delegator writes itself is a few words, and it is told so.
    rig.engine().choose(std::nullopt, false);
    rig.engine().name_session("one", {}, "Question: Hello\nAnswer: High");
    std::vector<Engine::SessionName> names;
    CHECK(eventually(
        [&] {
            for (Engine::SessionName& name : rig.engine().take_session_names()) {
                names.push_back(std::move(name));
            }
            return !names.empty();
        },
        60.0));
    CHECK(!names.empty() && names.front().name == "Low");
    if (!names.empty()) {
        std::printf("      named: %s\n", names.front().name.c_str());
    }
}

// ---------------------------------------------------------------------------
// The box's expert, loaded at once, and what stays beside it

MODEL_TEST(an_expert_picked_in_the_box_is_loaded_once_and_its_first_prompt_waits_for_no_load) {
    // The box loads the expert it is set to at once, and asks for the room a
    // turn with the tools is given, as the turn asks, so the first prompt is
    // answered by that copy. It asked for less, and the turn read the whole
    // file again with nothing said about it, no ring, no "swapping in" and no
    // time to it.
    const std::filesystem::path model = harness::test_model();
    Rig rig(script({}),
            [&model](Config& config) {
                local_seat(config, "programming", model);
                config.tools.actions = 1;
            },
            true, paths::runtimes_dir());
    if (!rig.ready()) {
        skipped();
        return;
    }
    rig.engine().choose(ExpertId("programming"), true);
    CHECK(eventually([&rig] { return loaded_for(rig.snapshot(), "programming"); }, 60.0));
    if (rig.snapshot().mood == Mood::Error) {
        harness::report_failure(__FILE__, __LINE__, "the box's load failed: " + rig.snapshot().status);
        return;
    }
    const std::size_t before = rig.statuses().size();
    const Turn        turn   = rig.ask("What is two plus two?", ExpertId("programming"));
    CHECK(!turn.failed);
    if (turn.failed) {
        std::printf("      %s\n", turn.reply.c_str());
    }
    CHECK_EQ(turn.load_ms, 0L);
    const std::vector<std::string> said = rig.statuses();
    for (std::size_t at = before; at < said.size(); ++at) {
        CHECK(!has(said[at], "swapping in"));
    }
    CHECK(held_for(rig.snapshot(), "programming"));
}

TEST(a_delegator_coming_back_after_a_prompt_is_stopped_by_an_expert_picked_meanwhile) {
    // The delegator is an MLX folder whose helper takes seconds to be ready,
    // as a large model takes to read. A prompt sent to one expert needs no
    // delegator, and once it is answered the delegator is brought back for
    // the next. An expert picked in the box meanwhile stops that, as it
    // stops a load for an earlier choice. Nothing could, and the delegator
    // held the cards the expert wanted until it had loaded.
    TempDir                     models;
    const std::filesystem::path folder = models.path() / "Slow-MLX";
    write_file(folder / "config.json", "{}");
    write_file(folder / "model.safetensors", "weights");
    write_file(folder / "scripted.json", json{{"start_pause", 8.0}}.dump());
    const ScopedMlxStandIn stand_in;
    Rig rig(script({reply("Writing here.")}), [&folder](Config& config) { config.router.model = folder.string(); });
    if (!rig.ready()) {
        skipped();
        return;
    }
    (void)rig.ask("Who is this?", ExpertId("writing"));
    // On its way back, its helper started and not ready yet.
    CHECK(eventually([&rig] { return rig.snapshot().delegator_unmeasured; }, 10.0));
    const auto picked = std::chrono::steady_clock::now();
    rig.engine().choose(ExpertId("programming"), true);
    CHECK(eventually([&rig] { return !rig.snapshot().delegator_unmeasured; }, 20.0));
    CHECK(std::chrono::steady_clock::now() - picked < std::chrono::seconds(4));
    CHECK(!delegating(rig.snapshot()));
}

MODEL_TEST(the_model_the_api_server_answers_with_stays_when_an_expert_is_picked) {
    // An expert picked in the box lets go of every model nobody is using but
    // its own, and the one the API server answers with. The next request is
    // for that, and it goes only for room.
    const std::filesystem::path model = harness::test_model();
    TempDir                     models;
    const std::filesystem::path other = another_name_for(model, models.path());
    Rig rig(script({}),
            [&](Config& config) {
                local_seat(config, "programming", model);
                local_seat(config, "writing", other);
                config.server.enabled = true;
                config.server.port    = 0;
                config.server.model   = model.string();
            },
            true, paths::runtimes_dir());
    if (!rig.ready()) {
        skipped();
        return;
    }
    // In memory for Programming, whose file the server answers with.
    rig.engine().choose(ExpertId("programming"), true);
    CHECK(eventually([&rig] { return loaded_for(rig.snapshot(), "programming"); }, 60.0));
    CHECK(held_for(rig.snapshot(), "programming"));
    // Writing picked, and loaded beside it.
    rig.engine().choose(ExpertId("writing"), true);
    CHECK(eventually([&rig] { return loaded_for(rig.snapshot(), "writing"); }, 60.0));
    CHECK(held_for(rig.snapshot(), "writing"));
    CHECK(held_for(rig.snapshot(), "programming"));
}

MODEL_TEST(the_model_the_api_server_makes_embeddings_with_stays_when_an_expert_is_picked) {
    // The server keeps two, one it answers with and one for embeddings, and
    // only the first was kept when an expert was picked in the box. The next
    // request for an embedding read its file again.
    TempDir                     models;
    const std::filesystem::path embedder = models.path() / "embedder.gguf";
    const std::filesystem::path other    = models.path() / "other.gguf";
    const ScriptedModel         any{{"Yes"}, {}};
    CHECK(any.write(embedder));
    CHECK(any.write(other));
    for (const bool serving : {true, false}) {
        Rig rig(script({}),
                [&](Config& config) {
                    local_seat(config, "programming", embedder);
                    local_seat(config, "writing", other);
                    config.experts["programming"].n_ctx = 2048;
                    config.experts["writing"].n_ctx     = 2048;
                    config.server.enabled               = serving;
                    config.server.port                  = 0;
                    config.server.embeddings            = embedder.string();
                },
                true, paths::runtimes_dir());
        if (!rig.ready()) {
            skipped();
            return;
        }
        // In memory for Programming, which has the same file.
        rig.engine().choose(ExpertId("programming"), true);
        CHECK(eventually([&rig] { return loaded_for(rig.snapshot(), "programming"); }, 60.0));
        CHECK(held_for(rig.snapshot(), "programming"));
        // Writing picked. With the server off there is no next request, and
        // what nobody is using goes as it always did.
        rig.engine().choose(ExpertId("writing"), true);
        CHECK(eventually([&rig] { return loaded_for(rig.snapshot(), "writing"); }, 60.0));
        CHECK(held_for(rig.snapshot(), "writing"));
        CHECK_EQ(held_for(rig.snapshot(), "programming"), serving);
    }
}

MODEL_TEST(the_delegator_the_api_server_answers_with_stays_when_an_expert_is_picked) {
    // With nothing named for it, the API server answers with the delegator,
    // which an expert picked in the box let go, and again after every prompt.
    // It stays now unless the expert needs its room, as for a prompt to that
    // expert.
    const std::filesystem::path model = harness::test_model();
    TempDir                     models;
    const std::filesystem::path other = another_name_for(model, models.path());
    Rig rig(script({reply("Programming here.")}),
            [&](Config& config) {
                config.router.model = model.string();
                config.router.n_ctx = 1024;
                local_seat(config, "writing", other);
                config.server.enabled = true;
                config.server.port    = 0;
                config.server.model.clear();
            },
            true, paths::runtimes_dir());
    if (!rig.ready()) {
        skipped();
        return;
    }
    // The delegator in memory, as the box set back to it brings it.
    rig.engine().choose(std::nullopt, true);
    CHECK(eventually([&rig] { return delegating(rig.snapshot()); }, 60.0));
    // Writing picked, and loaded beside it.
    rig.engine().choose(ExpertId("writing"), true);
    CHECK(eventually([&rig] { return loaded_for(rig.snapshot(), "writing"); }, 60.0));
    CHECK(held_for(rig.snapshot(), "writing"));
    CHECK(delegating(rig.snapshot()));
    // And after a prompt, which lets go of a delegator nobody answers with.
    const Turn turn = rig.ask("Who is this?", ExpertId("programming"));
    CHECK_EQ(turn.reply, std::string("Programming here."));
    CHECK(!eventually([&rig] { return !delegating(rig.snapshot()); }, 1.5));
}

#if !defined(_WIN32)
TEST(an_mlx_expert_stays_until_its_room_is_wanted) {
    // Its server was stopped after every turn it was not chosen for in the
    // box, and once for the choice before the one just made, so a question
    // to it was a load. It stays now as any expert does, and goes when
    // another model is chosen.
    TempDir                     models;
    const std::filesystem::path folder = models.path() / "Tiny-MLX";
    write_file(folder / "config.json", "{\"quantization\": {\"group_size\": 64, \"bits\": 4}}");
    write_file(folder / "model.safetensors", "weights");
    const auto starts = [&folder] {
        const std::string log = read_file(folder / "starts.txt");
        return std::count(log.begin(), log.end(), '\n');
    };
    Rig rig(script({reply("One."), reply("Two."), reply("Three.")}), [&folder](Config& config) {
        local_seat(config, "programming", folder);
        bring_mlx_stand_in(test_python());
    });
    if (!rig.ready()) {
        skipped();
        return;
    }
    const auto here  = [&rig] { return held_for(rig.snapshot(), "programming"); };
    const auto asked = [&rig] { return rig.ask("What does the readme say?", ExpertId("writing")).reply; };

    // Picked, it is brought up. Nobody's choice any more, it stays, through
    // a turn that is another's and is a provider's.
    rig.engine().choose(ExpertId("programming"), true);
    CHECK(eventually(here, 60.0));
    if (!here()) {
        std::printf("      %s\n", rig.snapshot().status.c_str());
        return;
    }
    CHECK_EQ(starts(), 1);
    CHECK(rig.snapshot().resident == ExpertId("programming"));
    rig.engine().choose(std::nullopt, false);
    CHECK_EQ(asked(), std::string("One."));
    // A turn is begun once what tidies up after the last is done.
    CHECK_EQ(asked(), std::string("Two."));
    CHECK(here());
    CHECK_EQ(starts(), 1);

    // Another picked, it goes, and picked again it is started again.
    rig.engine().choose(ExpertId("writing"), false);
    CHECK(eventually([&here] { return !here(); }, 30.0));
    CHECK(!rig.snapshot().resident);
    rig.engine().choose(ExpertId("programming"), true);
    CHECK(eventually(here, 60.0));
    CHECK_EQ(starts(), 2);
    CHECK_EQ(asked(), std::string("Three."));
    CHECK(here());
}
#endif

TEST(a_load_that_throws_is_a_load_that_failed_and_leaves_nothing_drawn_as_loading) {
    // llama.cpp says some of what is wrong with a file by throwing. The seat
    // was drawn as loading ever after, and the turn went down with it.
    TempDir                     models;
    const std::filesystem::path broken    = models.path() / "broken.gguf";
    const std::filesystem::path delegator = models.path() / "delegator.gguf";
    write_file(broken, "GGUF, or so it says");
    write_file(delegator, "GGUF, or so it says");
    Rig rig(script({reply("It says hello."), reply("A loop repeats a block.")}), [&](Config& config) {
        config.router.model = delegator.string();
        local_seat(config, "programming", broken);
    });
    if (!rig.ready()) {
        skipped();
        return;
    }
    // The delegator's: its row says why, and the prompt goes on keywords.
    rig.throw_when([](const Snapshot& now) { return now.delegator_progress >= 0.0F; });
    CHECK_EQ(rig.ask("What does the readme say?").reply, std::string("It says hello."));
    CHECK(rig.threw());
    CHECK_EQ(rig.snapshot().delegator_problem, std::string("missing tensor"));
    CHECK(rig.snapshot().delegator_progress < 0.0F);

    // An expert's is a load that failed like any other: the reason is said,
    // and the next expert takes the prompt.
    const auto loading = [](const Snapshot& now) {
        return seat_of(now, "programming").phase == SeatPhase::Loading;
    };
    rig.throw_when(loading);
    const Turn turn = rig.ask("How do I write a python loop?");
    CHECK(rig.threw());
    CHECK(!turn.failed);
    CHECK_EQ(turn.reply, std::string("A loop repeats a block."));
    CHECK(std::any_of(turn.actions.begin(), turn.actions.end(), [](const TurnAction& action) {
        return has(action.summary, "Programming could not load, so Writing takes this");
    }));
    CHECK(seat_of(rig.snapshot(), "programming").phase == SeatPhase::Dormant);

    // Picked in the box, it is said on the status line.
    rig.throw_when(loading);
    rig.engine().choose(ExpertId("programming"), true);
    CHECK(eventually([&rig] { return has(rig.snapshot().status, "did not load"); }, 30.0));
    CHECK(rig.threw());
    CHECK_EQ(rig.snapshot().status, std::string("Programming did not load: missing tensor"));
    CHECK(seat_of(rig.snapshot(), "programming").phase == SeatPhase::Dormant);
}

TEST(a_turn_says_how_long_it_waited_for_a_model_that_did_not_load) {
    // A slow load that ended in a failure showed no time, which is most of
    // what there was to say about it.
    TempDir                     models;
    const std::filesystem::path broken = models.path() / "broken.gguf";
    write_file(broken, "GGUF, or so it says");
    Rig rig(script({reply("A loop repeats a block.")}),
            [&](Config& config) { local_seat(config, "programming", broken); });
    if (!rig.ready()) {
        skipped();
        return;
    }
    // Nothing here can load it, with no runtime, and a slow disk is a wake
    // that dawdles.
    const auto slowly = [](bool thrown) {
        return [thrown](const Snapshot& now) {
            if (seat_of(now, "programming").phase != SeatPhase::Loading) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            return thrown;
        };
    };
    // Sent to one expert, the turn ends with its reason.
    rig.throw_when(slowly(false));
    const Turn refused = rig.ask("How do I write a python loop?", ExpertId("programming"));
    CHECK(refused.failed);
    CHECK(refused.load_ms >= 150);
    CHECK(refused.load_ms < 30000);

    rig.throw_when(slowly(true));
    const Turn thrown = rig.ask("How do I write a python loop?", ExpertId("programming"));
    CHECK(thrown.failed);
    CHECK_EQ(thrown.reply, std::string("missing tensor"));
    CHECK(thrown.load_ms >= 150);

    // Taken by the next expert, it was waited for all the same.
    rig.throw_when(slowly(false));
    const Turn taken = rig.ask("How do I write a python loop?");
    CHECK(!taken.failed);
    CHECK_EQ(taken.reply, std::string("A loop repeats a block."));
    CHECK(taken.load_ms >= 150);
    rig.throw_when({});
}

TEST(a_model_whose_runtime_is_not_here_is_refused_before_anything_is_loaded) {
    // Named, and with no wait and no row that says Loading for a thing that
    // was never going to load. MLX for its own folders, whatever this is.
    TempDir                     models;
    const std::filesystem::path folder = models.path() / "Some-MLX";
    write_file(folder / "config.json", "{\"quantization\": {\"group_size\": 64, \"bits\": 4}}");
    write_file(folder / "model.safetensors", "weights");
    Rig rig(script({reply("A loop repeats a block.")}),
            [&](Config& config) { local_seat(config, "programming", folder); });
    if (!rig.ready()) {
        skipped();
        return;
    }
    bool loading = false;
    const Turn turn = rig.ask("How do I write a python loop?", ExpertId("programming"), {}, [&](const Snapshot& now) {
        loading = loading || seat_of(now, "programming").phase == SeatPhase::Loading;
    });
    CHECK(turn.failed);
    CHECK(has(turn.reply, "MLX"));
    CHECK(!loading);
    CHECK_EQ(turn.load_ms, 0L);
}

TEST(an_expert_answers_on_the_runtime_chosen_for_it) {
    // SmaLLM, played by the stand-in: chosen for the format, and for one
    // expert against that.
    TempDir                     models;
    const std::filesystem::path tiny  = stand_in_model(models.path() / "a" / "tiny.gguf", {{"says", "From one."}});
    const std::filesystem::path other = stand_in_model(models.path() / "b" / "other.gguf", {{"says", "From another."}});
    Rig rig(script({reply("Never asked.")}), [&](Config& config) {
        local_seat(config, "programming", tiny);
        local_seat(config, "writing", other);
        config.runtimes["gguf"] = "smallm";
        bring_stand_in("0.8.3");
    });
    if (!rig.ready()) {
        skipped();
        return;
    }
    const Turn first = rig.ask("How do I write a python loop?", ExpertId("programming"));
    CHECK(!first.failed);
    CHECK_EQ(first.reply, std::string("From one."));
    CHECK(held_for(rig.snapshot(), "programming"));
    CHECK(rig.snapshot().resident == ExpertId("programming"));
    const std::vector<std::string> said = rig.statuses();
    CHECK(std::any_of(said.begin(), said.end(), [](const std::string& line) { return has(line, "on SmaLLM"); }));

    // Asked again it is there already, and another model takes its place.
    CHECK_EQ(rig.ask("And a python list?", ExpertId("programming")).reply, std::string("From one."));
    CHECK_EQ(stand_in_starts(tiny), std::size_t{1});
    CHECK_EQ(rig.ask("What does the readme say?", ExpertId("writing")).reply, std::string("From another."));
    CHECK(held_for(rig.snapshot(), "writing"));
    CHECK(!held_for(rig.snapshot(), "programming"));

    // One of them on llama.cpp instead, which these are no models for. What
    // is in memory on the other goes at once: nothing asks it any more.
    Config edited = rig.engine().config();
    edited.experts["writing"].runtime = "llama.cpp";
    rig.engine().apply_config(edited);
    CHECK(eventually([&rig] { return !held_for(rig.snapshot(), "writing"); }, 30.0));
    const Turn own = rig.ask("What does the readme say?", ExpertId("writing"));
    CHECK(own.failed);
    CHECK_EQ(stand_in_starts(other), std::size_t{1});

    // Deleted while its model is in memory, the model goes first.
    CHECK_EQ(rig.ask("How do I write a python loop?", ExpertId("programming")).reply, std::string("From one."));
    rig.engine().remove_runner("smallm");
    CHECK(eventually([] { return !runner::installed("smallm"); }, 30.0));
    CHECK(eventually([&rig] { return !held_for(rig.snapshot(), "programming"); }, 10.0));
    CHECK(!runner::status(*runner::find("smallm")).removing);
    runner::detail::settle();
}

/// What the stand-in was asked, without the word it is asked before it is
/// called ready.
std::vector<json> stand_in_asked(const std::filesystem::path& model) {
    std::vector<json> out;
    for (const json& one : stand_in_log(model)) {
        if (one.contains("asked") && one["asked"].value("stream", false)) {
            out.push_back(one["asked"]);
        }
    }
    return out;
}

TEST(an_expert_on_another_runtime_calls_tools_in_its_own_format) {
    TempDir                     models;
    const json                  call{{"name", "write_file"}, {"arguments", {{"path", "hello.txt"}, {"content", "hi there\n"}}}};
    // SmaLLM 0.8.3 leaves the end of gpt-oss's header on the name.
    const json                  more{{"name", "write_filejson"}, {"arguments", {{"path", "bye.txt"}, {"content", "see you\n"}}}};
    const std::filesystem::path tiny = stand_in_model(models.path() / "a" / "tiny.gguf",
                                                      {{"calls", {call, more}}, {"says", "Made hello.txt."}}, kToolTemplate);
    const std::filesystem::path none = stand_in_model(
        models.path() / "b" / "none.gguf", {{"untooled", "this model does not support tools"}, {"says", "In words."}}, kToolTemplate);
    Rig rig(script({reply("Never asked.")}), [&](Config& config) {
        local_seat(config, "programming", tiny);
        local_seat(config, "writing", none);
        config.runtimes["gguf"]    = "smallm";
        config.tools.auto_edits    = true;
        bring_stand_in("0.8.3");
    });
    if (!rig.ready()) {
        skipped();
        return;
    }
    const Turn turn = rig.ask("Make hello.txt, which says hi there", ExpertId("programming"));
    CHECK(!turn.failed);
    CHECK(has(turn.reply, "Made hello.txt."));
    CHECK_EQ(read_file(rig.project() / "hello.txt"), std::string("hi there\n"));
    CHECK_EQ(read_file(rig.project() / "bye.txt"), std::string("see you\n"));
    std::vector<json> asked = stand_in_asked(tiny);
    CHECK(asked.size() >= 3);
    if (asked.size() >= 3) {
        // Functions, and no lines to write in the instructions. The call and
        // what came of it are in the conversation the way it made it.
        CHECK(asked[0]["tools"].is_array());
        CHECK(!has(text_of(asked[0]["messages"][0]), "WRITE:"));
        const json& messages = asked[1]["messages"];
        CHECK_EQ(messages.back().value("role", ""), std::string("tool"));
        CHECK_EQ(messages[messages.size() - 2]["tool_calls"][0]["function"]["name"], json("write_file"));
        const json& after = asked[2]["messages"];
        CHECK_EQ(after[after.size() - 2]["tool_calls"][0]["function"]["name"], json("write_file"));
    }

    // One that takes none is told the lines, from its first answer on.
    CHECK_EQ(rig.ask("What does the readme say?", ExpertId("writing")).reply, std::string("In words."));
    CHECK_EQ(rig.ask("And the rest of it?", ExpertId("writing")).reply, std::string("In words."));
    asked = stand_in_asked(none);
    CHECK_EQ(asked.size(), std::size_t{3});
    if (asked.size() == 3) {
        CHECK(asked[0].contains("tools"));
        CHECK(!asked[1].contains("tools") && !asked[2].contains("tools"));
        CHECK(has(text_of(asked[1]["messages"][0]), "WRITE:"));
        CHECK(has(text_of(asked[2]["messages"][0]), "WRITE:"));
    }
}

TEST(a_template_that_puts_the_tools_in_the_question_is_told_to_keep_them_out) {
    TempDir                     models;
    const std::filesystem::path llama = stand_in_model(
        models.path() / "a" / "llama.gguf", {{"says", "Hello."}},
        std::string("{%- if not tools_in_user_message is defined %}{%- set tools_in_user_message = true %}{%- endif %}") + kToolTemplate);
    const std::filesystem::path other = stand_in_model(models.path() / "b" / "other.gguf", {{"says", "Hello."}}, kToolTemplate);
    Rig rig(script({reply("Never asked.")}), [&](Config& config) {
        local_seat(config, "programming", llama);
        local_seat(config, "writing", other);
        config.runtimes["gguf"] = "smallm";
        bring_stand_in("0.8.3");
    });
    if (!rig.ready()) {
        skipped();
        return;
    }
    CHECK_EQ(rig.ask("Say hello.", ExpertId("programming")).reply, std::string("Hello."));
    CHECK_EQ(rig.ask("Say hello.", ExpertId("writing")).reply, std::string("Hello."));
    std::vector<json> asked = stand_in_asked(llama);
    CHECK_EQ(asked.size(), std::size_t{1});
    CHECK(!asked.empty() && asked[0].contains("tools") && asked[0]["chat_template_kwargs"] == json({{"tools_in_user_message", false}}));
    asked = stand_in_asked(other);
    CHECK_EQ(asked.size(), std::size_t{1});
    CHECK(!asked.empty() && asked[0].contains("tools") && !asked[0].contains("chat_template_kwargs"));
}

TEST(a_reply_that_its_server_cannot_read_is_asked_for_again) {
    // llama.cpp's server takes "$$\\text{" for the start of a call, and gives
    // up on the whole answer when it was none. The next one is another, and
    // one told the lines cannot be misread.
    TempDir                     models;
    const std::filesystem::path once  = stand_in_model(models.path() / "a" / "once.gguf",
                                                       {{"garbled", 1}, {"says", "It is Tokyo."}}, kToolTemplate);
    const std::filesystem::path twice = stand_in_model(models.path() / "b" / "twice.gguf",
                                                       {{"garbled", 3}, {"says", "It is Tokyo."}}, kToolTemplate);
    Rig rig(script({reply("Never asked.")}), [&](Config& config) {
        local_seat(config, "programming", once);
        local_seat(config, "writing", twice);
        config.runtimes["gguf"] = "smallm";
        bring_stand_in("0.8.3");
    });
    if (!rig.ready()) {
        skipped();
        return;
    }
    for (const char* expert : {"programming", "writing"}) {
        const Turn turn = rig.ask("What is the capital of Japan?", ExpertId(expert));
        CHECK(!turn.failed);
        CHECK_EQ(turn.reply, std::string("It is Tokyo."));
        CHECK(turn.actions.empty());
    }
    std::vector<json> asked = stand_in_asked(once);
    CHECK_EQ(asked.size(), std::size_t{2});
    if (asked.size() == 2) {
        CHECK(asked[0].contains("tools") && asked[1].contains("tools"));
    }
    asked = stand_in_asked(twice);
    CHECK_EQ(asked.size(), std::size_t{3});
    if (asked.size() == 3) {
        CHECK(asked[0].contains("tools") && asked[1].contains("tools") && !asked[2].contains("tools"));
        CHECK(has(text_of(asked[2]["messages"][0]), "WRITE:"));
    }
}

TEST(a_model_whose_calls_have_no_mark_is_told_of_the_tools_and_its_server_is_not) {
    // Llama 3's. A server gives up on its replies at the first brace, or
    // leaves the call in the answer, so its calls are read here.
    TempDir                     models;
    const std::filesystem::path llama = stand_in_model(
        models.path() / "a" / "llama.gguf",
        {{"garbled", 9}, {"untooled", "It takes no tools."},
         {"says", "Writing it.\n\n{\"name\": \"write_file\", \"parameters\": {\"path\": \"a.css\", \"content\": \"p {}\"}}"}}, kBareToolTemplate);
    const std::filesystem::path plain = stand_in_model(
        models.path() / "b" / "plain.gguf",
        {{"garbled", 9}, {"says", "It is `{\"name\": \"John\"}` in JSON."}}, kBareToolTemplate);
    Rig rig(script({reply("Never asked.")}), [&](Config& config) {
        local_seat(config, "programming", llama);
        local_seat(config, "writing", plain);
        config.runtimes["gguf"] = "smallm";
        config.tools.auto_edits = true;
        bring_stand_in("0.8.3");
    });
    if (!rig.ready()) {
        skipped();
        return;
    }
    Turn turn = rig.ask("Make me a style sheet.", ExpertId("programming"));
    CHECK(!turn.failed);
    CHECK(!turn.actions.empty());
    CHECK_EQ(read_file(rig.project() / "a.css"), std::string("p {}\n"));
    CHECK(!has(turn.reply, "write_file"));
    const std::vector<json> asked = stand_in_asked(llama);
    CHECK(asked.size() >= 2);
    for (const json& one : asked) {
        CHECK(!one.contains("tools") && !one.contains("tool_choice"));
    }
    if (asked.size() >= 2) {
        for (const json& one : {asked[0], asked[1]}) {
            const std::string told = text_of(one["messages"][0]);
            CHECK(told.starts_with("You have access to the following functions."));
            CHECK(has(told, "\"name\": \"write_file\""));
            CHECK(!has(told, "WRITE:"));
        }
        // The call goes back as one, for the template to write.
        const json& back = asked[1]["messages"][asked[1]["messages"].size() - 2];
        CHECK_EQ(back["tool_calls"][0]["function"]["name"], json("write_file"));
    }

    turn = rig.ask("What is a name in JSON?", ExpertId("writing"));
    CHECK(!turn.failed);
    CHECK_EQ(turn.reply, std::string("It is `{\"name\": \"John\"}` in JSON."));
    CHECK_EQ(stand_in_asked(plain).size(), std::size_t{1});
}

TEST(a_model_whose_template_leaves_its_calls_out_finds_them_in_its_own_words) {
    // LiquidAI's own files of LFM2.5 1.2B and 350M: the template tells the
    // model of the tools and never of a call it made. They were told the lines
    // for that, and got 64 and 3 of 120 small jobs with files right, against
    // 114 and 77 this way.
    CHECK(detail::leaves_calls_out(kCallsLeftOutTemplate));
    CHECK(detail::speaks_tools(kCallsLeftOutTemplate));
    // Not LFM2's, with a mark at either end of the list, nor one that writes
    // the calls itself.
    std::string       marked = kCallsLeftOutTemplate;
    const std::string list   = "List of tools: [";
    marked.replace(marked.find(list), list.size(), "List of tools: <|tool_list_start|>[");
    for (const std::string& other : {marked, std::string(kToolTemplate), kCallsLeftOutTemplate + std::string("{# tool_calls #}"), std::string()}) {
        CHECK(!detail::leaves_calls_out(other));
    }
    CHECK(!detail::speaks_tools(marked));

    const auto call = [](const char* name, const char* arguments) {
        return json{{"type", "function"}, {"function", {{"name", name}, {"arguments", arguments}}}};
    };
    const json written = detail::with_calls_in_words(json::array(
        {json{{"role", "user"}, {"content", "Do it."}},
         json{{"role", "assistant"}, {"content", nullptr},
              {"tool_calls", {call("write_file", R"({"path":"it's.txt","content":"one\n\"two\" \\ é","at":3})")}}},
         json{{"role", "assistant"}, {"content", "And "},
              {"tool_calls", {call("a", R"({"on":true,"off":false,"none":null,"list":["x",1]})"), call("b", ""), call("c", "{")}}},
         json{{"role", "assistant"}, {"content", {{{"type", "text"}, {"text", "Parts."}}}}, {"tool_calls", {call("d", "{}")}}},
         json{{"role", "assistant"}, {"content", "Done."}, {"tool_calls", json::array()}}}));
    CHECK_EQ(written.size(), std::size_t{5});
    CHECK_EQ(written[1], json({{"role", "assistant"},
                               {"content", R"(<|tool_call_start|>[write_file(path='it\'s.txt', content='one\n"two" \\ é', at=3)]<|tool_call_end|>)"}}));
    CHECK_EQ(written[2], json({{"role", "assistant"},
                               {"content", R"(And <|tool_call_start|>[a(on=True, off=False, none=None, list=["x",1]), b(), c()]<|tool_call_end|>)"}}));
    CHECK_EQ(written[3]["content"][1], json({{"type", "text"}, {"text", "<|tool_call_start|>[d()]<|tool_call_end|>"}}));
    CHECK_EQ(written[4]["content"], json("Done."));

    // And so on another runtime, which reads the calls as it reads any.
    TempDir                     models;
    const std::filesystem::path model = stand_in_model(
        models.path() / "lfm.gguf",
        {{"calls", {json{{"name", "write_file"}, {"arguments", {{"content", "hello"}, {"path", "a.txt"}}}}}}, {"says", "Made it."}},
        kCallsLeftOutTemplate);
    Rig rig(script({reply("Never asked.")}), [&](Config& config) {
        local_seat(config, "programming", model);
        config.runtimes["gguf"] = "smallm";
        config.tools.auto_edits = true;
        bring_stand_in("0.8.3");
    });
    if (!rig.ready()) {
        skipped();
        return;
    }
    const Turn turn = rig.ask("Make a file.", ExpertId("programming"));
    CHECK(!turn.failed);
    CHECK_EQ(turn.reply, std::string("Made it."));
    CHECK_EQ(read_file(rig.project() / "a.txt"), std::string("hello\n"));
    const std::vector<json> asked = stand_in_asked(model);
    CHECK(asked.size() >= 2);
    if (asked.size() >= 2) {
        CHECK(asked[0].contains("tools") && asked[1].contains("tools"));
        const json& messages = asked[1]["messages"];
        const json& back     = messages[messages.size() - 2];
        CHECK_EQ(back["role"], json("assistant"));
        CHECK_EQ(text_of(back), std::string("<|tool_call_start|>[write_file(content='hello', path='a.txt')]<|tool_call_end|>"));
        CHECK(!back.contains("tool_calls"));
        CHECK_EQ(messages.back()["role"], json("tool"));
    }
}

TEST(a_model_that_turns_questions_down_when_it_has_tools_gets_them_for_work_alone) {
    // LFM2.5, with either of its templates. "I can't tell jokes, the available
    // functions are about files" was its answer to most of what it was asked.
    CHECK(detail::turns_questions_down(kCallsLeftOutTemplate));
    CHECK(detail::turns_questions_down(kCallsLeftOutTemplate + std::string("{# tool_calls #}")));
    CHECK(!detail::turns_questions_down(kToolTemplate));
    CHECK(!detail::turns_questions_down("List of tools: <|tool_list_start|>["));

    TempDir                     models;
    const std::filesystem::path model = stand_in_model(
        models.path() / "lfm.gguf",
        {{"calls", {json{{"name", "write_file"}, {"arguments", {{"content", "hello"}, {"path", "a.txt"}}}}}}, {"says", "Here."}},
        kCallsLeftOutTemplate);
    Rig rig(script({reply("Never asked.")}), [&](Config& config) {
        local_seat(config, "programming", model);
        config.runtimes["gguf"] = "smallm";
        config.tools.auto_edits = true;
        bring_stand_in("0.8.3");
    });
    if (!rig.ready()) {
        skipped();
        return;
    }
    // A question, then work, then what goes on from work.
    std::size_t before = 0;
    const auto  first  = [&](const char* prompt) {
        CHECK(!rig.ask(prompt, ExpertId("programming")).failed);
        const std::vector<json> asked = stand_in_asked(model);
        CHECK(asked.size() > before);
        const json one = asked.size() > before ? asked[before] : json{{"messages", {json::object()}}};
        before         = asked.size();
        return one;
    };
    const json joke = first("Tell me a joke.");
    CHECK(!joke.contains("tools"));
    CHECK(has(text_of(joke["messages"][0]), "WRITE:"));
    CHECK(first("Make a file.").contains("tools"));
    CHECK(std::filesystem::exists(rig.project() / "a.txt"));
    CHECK(first("Once more, in blue.").contains("tools"));
}

MODEL_TEST(a_model_here_whose_template_leaves_its_calls_out_reads_them_too) {
    ScriptedModel script;
    script.says          = {"Done", "."};
    script.chat_template = kCallsLeftOutTemplate;
    const Scripted scripted(script, /*sequences=*/4);
    if (scripted.model == nullptr) {
        return;
    }
    CHECK(scripted.model->speaks_tools());
    CHECK(scripted.model->tools_for_work_only());
    // How long the prompt is, a token for each letter, with a call in it that
    // says `written` and with those words in its place.
    const auto read = [&](const json& message) {
        OpenChat asked;
        asked.messages = json::array({json{{"role", "user"}, {"content", "Hi"}}, message,
                                      json{{"role", "tool"}, {"tool_call_id", "call1"}, {"content", "It is there."}}});
        asked.tools    = json::parse(R"([{"type": "function", "function": {"name": "read_file", "description": "Read a file",
            "parameters": {"type": "object", "properties": {"path": {"type": "string"}}, "required": ["path"]}}}])");
        asked.params   = scripted.params;
        const OpenChatResult result = scripted.model->open_chat(asked, {});
        CHECK_EQ(result.error, std::string());
        return result.stats.prompt_tokens;
    };
    const int called = read(json{{"role", "assistant"}, {"content", nullptr},
                                 {"tool_calls", {json{{"id", "call1"}, {"type", "function"},
                                                      {"function", {{"name", "read_file"}, {"arguments", R"({"path":"a.py"})"}}}}}}});
    const int spelled = read(json{{"role", "assistant"}, {"content", "<|tool_call_start|>[read_file(path='a.py')]<|tool_call_end|>"}});
    CHECK_EQ(called, spelled);
    CHECK(spelled > read(json{{"role", "assistant"}, {"content", ""}}));
}

TEST(a_chat_that_outgrew_the_context_lets_go_of_what_was_said_first) {
    // The tools a model is given in its own format are in none of the
    // messages, and are counted with them all the same. What is said of them is
    // an estimate on another runtime, which its server may put right.
    TempDir                     models;
    const std::filesystem::path model = stand_in_model(models.path() / "tiny.gguf",
                                                       {{"holds", 12000}, {"says", "It fits now."}}, kToolTemplate);
    Rig rig(script({reply("Never asked.")}), [&](Config& config) {
        local_seat(config, "programming", model);
        config.runtimes["gguf"]                  = "smallm";
        config.experts["programming"].n_ctx      = 8192;
        config.experts["programming"].max_tokens = -1;
        bring_stand_in("0.8.3");
    });
    if (!rig.ready()) {
        skipped();
        return;
    }
    CHECK_EQ(rig.ask("What is here?", ExpertId("programming")).reply, std::string("It fits now."));
    std::vector<json> asked = stand_in_asked(model);
    CHECK_EQ(asked.size(), std::size_t{1});
    if (asked.empty()) {
        return;
    }
    const std::size_t tools = asked[0]["tools"].dump().size();
    CHECK(static_cast<std::size_t>(rig.snapshot().context_used) > tools / 3);

    std::vector<ChatMessage> before;
    for (int i = 0; i < 4; ++i) {
        before.push_back({"user", "question " + std::to_string(i) + " " + std::string(2400, 'x')});
        before.push_back({"assistant", "answer " + std::to_string(i)});
    }
    rig.engine().restore_history(before);
    const Turn turn = rig.ask("And now?", ExpertId("programming"));
    CHECK(!turn.failed);
    CHECK_EQ(turn.reply, std::string("It fits now."));
    CHECK_EQ(turn.actions.size(), std::size_t{1});
    if (!turn.actions.empty()) {
        CHECK(has(turn.actions[0].summary, " to stay inside the context"));
    }
    asked = stand_in_asked(model);
    CHECK_EQ(asked.size(), std::size_t{3});
    if (asked.size() == 3) {
        CHECK_EQ(asked[1]["messages"].size(), std::size_t{10});
        CHECK(asked[2]["messages"].size() < std::size_t{10});
        CHECK(has(text_of(asked[2]["messages"].back()), "And now?"));
    }
}

TEST(a_chat_with_no_folder_open_lets_go_of_what_was_said_first_as_well) {
    // SmaLLM says that a prompt does not fit, and not how long it is. The turn
    // ended there, with every exchange still in it, and so did each after.
    TempDir                     models;
    const std::filesystem::path model = stand_in_model(
        models.path() / "tiny.gguf",
        {{"holds", 3500}, {"full", "the prompt does not fit in the context window"}, {"says", "It fits now."}});
    Rig rig(script({reply("Never asked.")}),
            [&](Config& config) {
                local_seat(config, "programming", model);
                config.runtimes["gguf"]                  = "smallm";
                config.experts["programming"].n_ctx      = 2048;
                config.experts["programming"].max_tokens = -1;
                bring_stand_in("0.8.3");
            },
            /*with_project=*/false);
    if (!rig.ready()) {
        skipped();
        return;
    }
    std::vector<ChatMessage> before;
    for (int i = 0; i < 4; ++i) {
        before.push_back({"user", "question " + std::to_string(i) + " " + std::string(900, 'x')});
        before.push_back({"assistant", "answer " + std::to_string(i)});
    }
    rig.engine().restore_history(before);
    const Turn turn = rig.ask("And now?", ExpertId("programming"));
    CHECK(!turn.failed);
    CHECK_EQ(turn.reply, std::string("It fits now."));
    CHECK_EQ(turn.actions.size(), std::size_t{1});
    CHECK(!turn.actions.empty() && has(turn.actions[0].summary, " to stay inside the context"));
    const std::vector<json> asked = stand_in_asked(model);
    CHECK_EQ(asked.size(), std::size_t{2});
    CHECK(!asked.empty() && has(text_of(asked.back()["messages"].back()), "And now?"));

    // One question that is too long by itself is said to be, and which
    // setting would make room for it.
    rig.engine().restore_history({});
    const Turn alone = rig.ask(std::string(4000, 'y'), ExpertId("programming"));
    CHECK(alone.failed);
    CHECK(has(alone.reply, "this request does not fit: "));
    CHECK(has(alone.reply, " of 2048 tokens. Raise \"Context\" in Settings, Generation."));
}

TEST(the_api_server_offers_tools_to_a_model_on_another_runtime) {
    TempDir                     models;
    const json                  call{{"name", "get_weather"}, {"arguments", {{"city", "Paris"}}}};
    const std::filesystem::path model = stand_in_model(models.path() / "tiny.gguf", {{"calls", {call}}}, kToolTemplate);
    Rig rig(script({}), [&](Config& config) {
        config.server.enabled   = true;
        config.server.port      = 0;
        config.server.model     = model.string();
        config.runtimes["gguf"] = "smallm";
        bring_stand_in("0.8.3");
    });
    if (!rig.ready()) {
        skipped();
        return;
    }
    CHECK(eventually([&rig] { return rig.engine().server_status().port != 0; }, 10.0));
    util::http::Request request;
    request.method          = "POST";
    request.url             = "http://127.0.0.1:" + std::to_string(rig.engine().server_status().port) + "/v1/chat/completions";
    request.timeout_seconds = 60;
    request.headers.push_back({"Content-Type", "application/json"});
    json body{{"model", "tiny.gguf"},
              {"messages", {{{"role", "user"}, {"content", "How is the weather in Paris?"}}}},
              {"tools", {{{"type", "function"}, {"function", {{"name", "get_weather"}, {"parameters", {{"type", "object"}}}}}}}}};
    request.body = body.dump();
    const util::http::Response called = util::http::send(request);
    CHECK_EQ(called.status, 200);
    const json message = json::parse(called.body, nullptr, false)["choices"][0]["message"];
    CHECK_EQ(message["tool_calls"][0]["function"]["name"], json("get_weather"));
    CHECK_EQ(message["tool_calls"][0]["function"]["arguments"], json(R"({"city":"Paris"})"));

    // And with what came of it, the answer.
    body["messages"].push_back(message);
    body["messages"].push_back({{"role", "tool"}, {"tool_call_id", message["tool_calls"][0]["id"]}, {"content", "Sunny"}});
    request.body = body.dump();
    CHECK(has(util::http::send(request).body, "Hello from the stand-in."));
}

/// Asks the API server of `rig` for a chat completion, once it listens.
util::http::Response completion_from(Rig& rig, const json& body) {
    CHECK(eventually([&rig] { return rig.engine().server_status().port != 0; }, 10.0));
    util::http::Request request;
    request.method          = "POST";
    request.url             = "http://127.0.0.1:" + std::to_string(rig.engine().server_status().port) + "/v1/chat/completions";
    request.timeout_seconds = 120;
    request.headers.push_back({"Content-Type", "application/json"});
    request.body = body.dump();
    return util::http::send(request);
}

const json kWave = json::array({json{{"type", "function"}, {"function", {{"name", "wave"}}}}});

TEST(the_api_server_leaves_a_runtime_to_say_whether_a_prompt_fits) {
    // Our own count of a prompt for another runtime is an estimate, and a high
    // one: a request that would have fitted was refused by it.
    TempDir                     models;
    const std::filesystem::path model = stand_in_model(models.path() / "tiny.gguf",
                                                       {{"holds", 3000}, {"untooled", "tools are not supported here"}}, kToolTemplate);
    Rig rig(script({}), [&](Config& config) {
        config.server.enabled   = true;
        config.server.port      = 0;
        config.server.model     = model.string();
        config.defaults.n_ctx   = 512;
        config.runtimes["gguf"] = "smallm";
        bring_stand_in("0.8.3");
    });
    if (!rig.ready()) {
        skipped();
        return;
    }
    const auto asking = [](std::size_t length) {
        return json{{"model", "tiny.gguf"}, {"messages", {{{"role", "user"}, {"content", std::string(length, 'x')}}}}};
    };
    util::http::Response answered = completion_from(rig, asking(2400));
    CHECK_EQ(answered.status, 200);
    CHECK(has(answered.body, "Hello from the stand-in."));
    answered = completion_from(rig, asking(6000));
    CHECK_EQ(answered.status, 400);
    CHECK(has(answered.body, "context_length_exceeded"));

    // Tools it turns down are llama.cpp's to try, which cannot read this file.
    // What was wrong with them is what is said then, and once it has said that
    // it takes none, it is not asked again.
    json tooled     = asking(20);
    tooled["tools"] = kWave;
    for (const char* why : {"tools are not supported here", "This model takes no tools on SmaLLM"}) {
        answered = completion_from(rig, tooled);
        CHECK_EQ(answered.status, 400);
        CHECK(has(answered.body, why));
    }
}

MODEL_TEST(the_api_server_asks_llama_cpp_when_a_runtime_turns_the_tools_down) {
    TempDir                     models;
    const std::filesystem::path model = models.path() / "paris.gguf";
    ScriptedModel               script_of;
    script_of.says          = {"Paris", "."};
    script_of.chat_template = kToolTemplate;
    CHECK(script_of.write(model));
    // What the stand-in does with it, after everything llama.cpp reads.
    std::ofstream(model, std::ios::binary | std::ios::app) << '\n' << json{{"untooled", "tools do not work here"}}.dump();
    Rig rig(script({}),
            [&](Config& config) {
                config.server.enabled   = true;
                config.server.port      = 0;
                config.server.model     = model.string();
                config.defaults.n_ctx   = 2048;
                config.runtimes["gguf"] = "smallm";
                bring_stand_in("0.8.3");
            },
            true, paths::runtimes_dir());
    if (!rig.ready()) {
        skipped();
        return;
    }
    const util::http::Response answered = completion_from(
        rig, json{{"model", "paris.gguf"}, {"messages", {{{"role", "user"}, {"content", "The capital of France?"}}}}, {"tools", kWave}});
    CHECK_EQ(answered.status, 200);
    CHECK(has(answered.body, "Paris."));
    const std::vector<json> log = stand_in_log(model);
    CHECK(std::any_of(log.begin(), log.end(), [](const json& one) { return one.contains("asked") && one["asked"].contains("tools"); }));
}

MODEL_TEST(the_api_server_asks_llama_cpp_for_what_only_it_can_do) {
    // A GGUF on another runtime is asked there, as the chat asks it. Text
    // completions, schemas and embeddings are not to be had that way, nor are
    // tools where that runtime or the model's template takes none, and they
    // were refused for a file llama.cpp reads as well.
    TempDir                     models;
    const std::filesystem::path model = another_name_for(harness::test_model(), models.path());
    Rig rig(script({}),
            [&](Config& config) {
                config.server.enabled   = true;
                config.server.port      = 0;
                config.server.model     = model.string();
                config.defaults.n_ctx   = 512;
                config.runtimes["gguf"] = "smallm";
                bring_stand_in("0.8.3");
            },
            true, paths::runtimes_dir());
    if (!rig.ready()) {
        skipped();
        return;
    }
    const auto post = [&](const std::string& path, json body) {
        body["model"] = model.filename().string();
        util::http::Request request;
        request.method          = "POST";
        request.url             = "http://127.0.0.1:" + std::to_string(rig.engine().server_status().port) + path;
        request.body            = body.dump();
        request.timeout_seconds = 120;
        request.headers.push_back({"Content-Type", "application/json"});
        return util::http::send(request);
    };
    const json hello = json::array({json{{"role", "user"}, {"content", "Hello"}}});
    CHECK(eventually([&rig] { return rig.engine().server_status().port != 0; }, 10.0));

    util::http::Response answered = post("/v1/chat/completions", json{{"messages", hello}});
    CHECK_EQ(answered.status, 200);
    CHECK(has(answered.body, "Hello from the stand-in."));
    CHECK_EQ(stand_in_starts(model), std::size_t{1});

    answered = post("/v1/completions", json{{"prompt", "Once upon a time"}, {"max_tokens", 4}});
    CHECK_EQ(answered.status, 200);
    CHECK(!has(answered.body, "stand-in"));
    answered = post("/v1/embeddings", json{{"input", "Once upon a time"}});
    CHECK_EQ(answered.status, 200);
    CHECK(has(answered.body, "embedding"));
    answered = post("/v1/chat/completions",
                    json{{"messages", hello}, {"max_tokens", 4}, {"tools", {{{"type", "function"}, {"function", {{"name", "wave"}}}}}}});
    CHECK(!has(answered.body, "stand-in"));
    CHECK(!has(answered.body, "takes no tools on"));

    // And the chat is still where it was.
    answered = post("/v1/chat/completions", json{{"messages", hello}});
    CHECK(has(answered.body, "Hello from the stand-in."));
    CHECK_EQ(stand_in_starts(model), std::size_t{1});
}

TEST(a_runtime_that_ends_in_the_middle_says_why_in_the_turn) {
    TempDir                     models;
    const std::filesystem::path heavy =
        stand_in_model(models.path() / "heavy.gguf", {{"says", "Half of this."}, {"breaks", "error: out of memory"}});
    Rig rig(script({reply("Never asked.")}), [&](Config& config) {
        local_seat(config, "programming", heavy);
        config.experts["programming"].runtime = "smallm";
        bring_stand_in("0.8.3");
    });
    if (!rig.ready()) {
        skipped();
        return;
    }
    const Turn turn = rig.ask("How do I write a python loop?", ExpertId("programming"));
    CHECK(turn.failed);
    // What came of it stays, and beside it why there is no more.
    CHECK_EQ(turn.reply, std::string("Half o"));
    CHECK(std::any_of(turn.actions.begin(), turn.actions.end(), [](const TurnAction& action) {
        return has(action.summary, "SmaLLM stopped by itself: error: out of memory");
    }));
    // The row is let go of with it, and the next prompt brings it up again.
    rig.ask("How do I write a python loop?", ExpertId("programming"));
    CHECK(stand_in_starts(heavy) >= 2);
}

TEST(an_expert_whose_file_is_gone_picked_in_the_box_lets_go_of_nothing_and_reads_as_missing) {
    // Writing's file is not there. Picked in the box, it has nothing to load,
    // so nothing goes for it and the delegator stays. Everything went first
    // once, and only then did the load find the file gone, and leave the seat
    // drawn as though it were there. A prompt sent to it fails, and leaves it
    // drawn as missing.
    TempDir                     models;
    const std::filesystem::path folder = models.path() / "Tiny-MLX";
    write_file(folder / "config.json", "{\"quantization\": {\"group_size\": 64, \"bits\": 4}}");
    write_file(folder / "model.safetensors", "weights");
    write_file(folder / "scripted.json",
               json{{"scores", {{"Programming", -0.1}, {"Answer", -0.1}}}, {"otherwise", -6.0}}.dump());
    const ScopedMlxStandIn      stand_in;
    const std::filesystem::path gone = models.path() / "gone.gguf";
    Rig rig(script({reply("A loop repeats a block.")}), [&](Config& config) {
        config.router.model             = folder.string();
        config.experts["writing"].model = gone.string();
        config.experts["writing"].provider.clear();
    });
    if (!rig.ready()) {
        skipped();
        return;
    }
    // Drawn as missing from the start, once the engine has read the seats.
    CHECK(eventually([&rig] { return seat_of(rig.snapshot(), "writing").phase == SeatPhase::Missing; }, 10.0));
    // The delegator in memory, from routing a prompt.
    const Turn routed = rig.ask("How do I write a python loop?");
    CHECK(routed.route && routed.route->expert == "programming");
    CHECK(delegating(rig.snapshot()));
    // Picked, with nothing to load, and so nothing let go for it.
    rig.engine().choose(ExpertId("writing"), true);
    CHECK(eventually([&rig] { return has(rig.snapshot().status, "did not load"); }, 10.0));
    CHECK(has(rig.snapshot().status, "Writing did not load: model file not found"));
    CHECK(delegating(rig.snapshot()));
    CHECK(seat_of(rig.snapshot(), "writing").phase == SeatPhase::Missing);
    // Sent to it, the prompt fails, and the seat still reads as missing.
    const Turn sent = rig.ask("Who is this?", ExpertId("writing"));
    CHECK(sent.failed);
    CHECK(seat_of(rig.snapshot(), "writing").phase == SeatPhase::Missing);
}
