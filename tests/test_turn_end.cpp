// SPDX-License-Identifier: MIT
//
// Where a reply ends: the marker a chat template writes after an assistant's
// message, found by rendering it, and a reply stopped where a model writes
// that marker out in words because its vocabulary has no token for it.
#include "test_helpers.hpp"

#include <condition_variable>
#include <mutex>

#include "crucible/llm/batch_chat.hpp"
#include "crucible/llm/loaded_model.hpp"
#include "crucible/llm/model_host.hpp"
#include "crucible/llm/open_chat.hpp"
#include "crucible/llm/turn_end.hpp"
#include "crucible/util/format.hpp"
#include "scripted_model.hpp"

namespace {

using Runs = std::vector<std::vector<std::string>>;

/// The markers `source` ends an assistant's turn with, last message and
/// middle one, with "</s>" for its eos_token.
Runs ends(const std::string& source) { return detail::ends_of(source, "<s>", "</s>").runs; }

/// A conversation written a message at a time: what comes before each role's
/// words, what comes after them, and how a reply opens.
std::string turns(const std::string& before, const std::string& after, const std::string& opening) {
    return "{%- for message in messages -%}{{- '" + before + "' -}}{{- message['content'] -}}{{- '" + after
         + "' -}}{%- endfor -%}{%- if add_generation_prompt -%}{{- '" + opening + "' -}}{%- endif -%}";
}

/// ChatML as it was handed round with a few hundred fine-tunes, which leaves
/// the last message open for a reply to go on from.
constexpr const char* kOpenEnded =
    "{% for message in messages %}{{'<|im_start|>' + message['role'] + '\\n' + message['content']}}"
    "{% if (loop.last and add_generation_prompt) or not loop.last %}{{ '<|im_end|>' + '\\n'}}{% endif %}{% endfor %}"
    "{% if add_generation_prompt and messages[-1]['role'] != 'assistant' %}{{ '<|im_start|>assistant\\n' }}{% endif %}";

/// Harmony, gpt-oss's: every message of a turn closed with <|end|>, the
/// thinking a message of its own, and the turn with <|return|>.
constexpr const char* kHarmony =
    "{%- for message in messages -%}"
    "{%- if message['role'] == 'assistant' -%}"
    "{%- if message['thinking'] -%}"
    "{{- '<|start|>assistant<|channel|>analysis<|message|>' + message['thinking'] + '<|end|>' -}}"
    "{%- endif -%}"
    "{{- '<|start|>assistant<|channel|>final<|message|>' + message['content'] -}}"
    "{{- '<|return|>' if loop.last and not add_generation_prompt else '<|end|>' -}}"
    "{%- else -%}"
    "{{- '<|start|>' + message['role'] + '<|message|>' + message['content'] + '<|end|>' -}}"
    "{%- endif -%}"
    "{%- endfor -%}"
    "{%- if add_generation_prompt -%}{{- '<|start|>assistant' -}}{%- endif -%}";

/// Shaped as Inkling's: a turn is messages, each closed with a marker of its
/// own, and the turn with another after the last.
constexpr const char* kMessages =
    "{%- for message in messages -%}"
    "{%- if message['role'] == 'assistant' -%}"
    "{%- if message['reasoning_content'] -%}"
    "{{- '<|model|><think>' + message['reasoning_content'] + '</think><|end_message|>' -}}"
    "{%- endif -%}"
    "{{- '<|model|><|text|>' + message['content'] + '<|end_message|><|end_sampling|>' -}}"
    "{%- else -%}"
    "{{- '<|user|>' + message['content'] + '<|end_message|>' -}}"
    "{%- endif -%}"
    "{%- endfor -%}"
    "{%- if add_generation_prompt -%}{{- '<|model|>' -}}{%- endif -%}";

/// Shaped as Nemotron Nano's: what is said before a call is a turn of its
/// own, closed as every turn is.
constexpr const char* kSaidThenCalled =
    "{%- if tools -%}{{- 'Tools: ' + (tools | tojson) + '\\n' -}}{%- endif -%}"
    "{%- for message in messages -%}"
    "{{- '<|turn|>' + message['role'] + '\\n' + (message['content'] or '') + '<|stop|>\\n' -}}"
    "{%- if message['tool_calls'] -%}"
    "{{- '<|turn|>assistant\\n<tool_call>{\"name\": \"' + message['tool_calls'][0]['function']['name'] + '\", "
    "\"arguments\": ' + (message['tool_calls'][0]['function']['arguments'] | tojson) + '}</tool_call><|stop|>\\n' -}}"
    "{%- endif -%}"
    "{%- endfor -%}"
    "{%- if add_generation_prompt -%}{{- '<|turn|>assistant\\n' -}}{%- endif -%}";

/// Shaped as Solar Open's: thinking and answers closed with the same marker,
/// calls with another, and the thinking of earlier turns not written at all.
constexpr const char* kClosedAlike =
    "{%- if tools -%}{{- 'Tools: ' + (tools | tojson) + '<|end|>' -}}{%- endif -%}"
    "{%- for message in messages -%}"
    "{%- if message['tool_calls'] -%}"
    "{{- '<|begin|>assistant<|tool_calls|>{\"name\": \"' + message['tool_calls'][0]['function']['name'] + '\", "
    "\"arguments\": ' + (message['tool_calls'][0]['function']['arguments'] | tojson) + '}<|calls|>' -}}"
    "{%- else -%}"
    "{{- '<|begin|>' + message['role'] + '<|content|>' + message['content'] + '<|end|>' -}}"
    "{%- endif -%}"
    "{%- endfor -%}"
    "{%- if add_generation_prompt -%}{{- '<|begin|>assistant' -}}{%- endif -%}";

/// Tools as Qwen's templates write them, over Gemma 2's end of turn.
constexpr const char* kCalling =
    "{%- if tools -%}{{- 'Tools:' -}}{%- for tool in tools -%}{{- ' ' + (tool | tojson) -}}{%- endfor -%}"
    "{{- '\\n' -}}{%- endif -%}"
    "{%- for message in messages -%}"
    "{{- '<start_of_turn>' + message['role'] + '\\n' + (message['content'] or '') -}}"
    "{%- for call in message['tool_calls'] or [] -%}"
    "{{- '\\n<tool_call>\\n{\"name\": \"' + call['function']['name'] + '\", \"arguments\": ' + "
    "(call['function']['arguments'] | tojson) + '}\\n</tool_call>' -}}"
    "{%- endfor -%}"
    "{{- '<end_of_turn>\\n' -}}"
    "{%- endfor -%}"
    "{%- if add_generation_prompt -%}{{- '<start_of_turn>assistant\\n' -}}{%- endif -%}";

/// Whether a case that loads a model has a runtime to load one with, which is
/// where a model is named.
bool can_load() {
    const char* named = std::getenv("CRUCIBLE_TEST_MODEL");
    return named != nullptr && *named != '\0';
}

/// A model that says what it is told to, loaded, with a folder of its own.
class Scripted {
public:
    explicit Scripted(const ScriptedModel& script, int sequences = 1)
        : host_((dir_.path() / "llama.log").string()) {
        const std::filesystem::path file = dir_.path() / "scripted.gguf";
        if (!script.write(file)) {
            return;
        }
        params.model       = file.string();
        params.path        = file.string();
        params.n_ctx       = 512 * sequences;
        params.sequences   = sequences;
        params.own_caches  = sequences > 1;
        params.temperature = 0.0F;
        params.max_tokens  = 64;
        std::string error;
        model = host_.acquire_expert("scripted", params, {}, {}, error);
        CHECK(model != nullptr);
        if (model == nullptr) {
            std::printf("      %s\n", error.c_str());
        }
    }
    ~Scripted() {
        host_.release_experts();
        llama_log_set(nullptr, nullptr);
    }
    Scripted(const Scripted&)            = delete;
    Scripted& operator=(const Scripted&) = delete;

    ModelParams  params;
    LoadedModel* model = nullptr;

    /// What it answers, a piece at a time as it was handed on, asked the
    /// chat's way.
    std::vector<std::string> chatted() const {
        std::vector<std::string>       pieces;
        ChatSink                       sink;
        const std::vector<ChatMessage> messages{{"user", "The capital of France?"}};
        sink.on_text = [&pieces](std::string_view text) { pieces.emplace_back(text); };
        const ChatResult result = model->chat(ChatRequest{messages, params, ""}, sink);
        CHECK(result.error.empty());
        CHECK(!result.stats.hit_limit);
        return pieces;
    }

    /// The same through its own template.
    std::vector<std::string> opened(const std::string& schema = {}) const {
        std::vector<std::string> pieces;
        OpenChat                 asked;
        asked.messages = nlohmann::json::array({{{"role", "user"}, {"content", "The capital of France?"}}});
        asked.schema   = schema;
        asked.params   = params;
        OpenChatSink sink;
        sink.on_delta = [&pieces](const OpenChatDelta& delta) { pieces.push_back(delta.content); };
        const OpenChatResult result = model->open_chat(asked, sink);
        CHECK_EQ(result.error, std::string());
        CHECK(!result.stats.hit_limit);
        return pieces;
    }

    /// And from a batch, as the Bench asks.
    std::vector<std::string> batched() const {
        std::vector<std::string> pieces;
        ChatSink                 sink;
        sink.on_text = [&pieces](std::string_view text) { pieces.emplace_back(text); };
        BatchChat batch(*model, 2);
        CHECK(batch.chat({{"user", "The capital of France?"}}, params, sink).error.empty());
        return pieces;
    }

private:
    TempDir   dir_;
    ModelHost host_;
};

std::string joined(const std::vector<std::string>& pieces) {
    std::string whole;
    for (const std::string& piece : pieces) {
        whole += piece;
    }
    return whole;
}

}  // namespace

TEST(what_a_chat_template_writes_after_a_reply_is_its_end_of_turn) {
    const auto twice = [](const std::string& mark) { return Runs{{mark}, {mark}}; };
    CHECK(ends(kGemma2Template) == twice("<end_of_turn>"));
    CHECK(ends("chatml") == twice("<|im_end|>"));
    // Llama 3's, EXAONE's in square brackets, and DeepSeek's, partly written
    // in characters past ASCII.
    CHECK(ends(turns("<|start_header_id|>' + message['role'] + '<|end_header_id|>\\n\\n", "<|eot_id|>",
                     "<|start_header_id|>assistant<|end_header_id|>\\n\\n"))
          == twice("<|eot_id|>"));
    CHECK(ends(turns("[|' + message['role'] + '|]", "[|endofturn|]\\n", "[|assistant|]"))
          == (Runs{{"[|endofturn|]"}, {"[|endofturn|]", "[|user|]"}}));
    CHECK(ends(turns("<｜' + message['role'] + '｜>", "<｜end▁of▁sentence｜>", "<｜assistant｜>"))
          == (Runs{{"<｜end▁of▁sentence｜>"}, {"<｜end▁of▁sentence｜>", "<｜user｜>"}}));
    // Mistral's, through the variable that holds the model's own token.
    CHECK(ends("{%- for message in messages -%}{%- if message['role'] == 'user' -%}{{- '[INST] ' + message['content'] "
               "+ ' [/INST]' -}}{%- else -%}{{- ' ' + message['content'] + eos_token -}}{%- endif -%}{%- endfor -%}")
          == (Runs{{"</s>"}, {"</s>", "[INST]"}}));
    // One that leaves the last message open still ends the ones before it.
    CHECK(ends(kOpenEnded) == (Runs{{}, {"<|im_end|>"}}));
    // GLM's ends a turn where the next one opens, which is how its model
    // ends one too.
    CHECK(ends(turns("<|' + message['role'] + '|>\\n", "", "<|assistant|>\\n")) == (Runs{{}, {"<|user|>"}}));
}

TEST(a_template_whose_turns_end_in_a_new_line_or_nothing_gives_no_marker) {
    const Runs none{{}, {}};
    CHECK(ends(turns("' + message['role'] + ': ", "\\n", "assistant: ")) == none);
    CHECK(ends(turns("### ' + message['role'] + ':\\n", "\\n\\n", "### assistant:\\n")) == none);
    CHECK(ends("{% for message in messages %}{{ message['content'] }}{% endfor %}") == none);
    // Llama 2's opening mark strikes text out in HTML, and is not an end.
    CHECK(ends(turns("<s>' + message['role'] + ' ", " ", "<s>assistant ")) == none);
    // And one that cannot be read says nothing, rather than something wrong.
    llama_log_set([](ggml_log_level, const char*, void*) {}, nullptr);
    CHECK(!detail::ends_of("{% if %}", "", "").read);
    CHECK(!detail::ends_of("", "", "").read);
    llama_log_set(nullptr, nullptr);
    CHECK(detail::opening_marks("\n<end_of_turn>\n<start_of_turn>user\n")
          == (std::vector<std::string>{"<end_of_turn>", "<start_of_turn>"}));
    for (const char* text : {"", "\n\nUser: ", "<3 that", "[1] a note", "<", "< |end|>", "a <|end|>", "<b"}) {
        CHECK(detail::opening_marks(text).empty());
    }
}

TEST(a_marker_a_template_also_writes_inside_a_turn_does_not_end_one) {
    // gpt-oss closes its thinking with the marker that closes its answer, so
    // a reply stopped at it would be all thinking.
    CHECK(ends(kHarmony) == (Runs{{}, {}}));
    // Inkling's messages end with one marker and its turn with a second.
    CHECK(ends(kMessages) == (Runs{{"<|end_sampling|>"}, {"<|end_sampling|>", "<|user|>"}}));
    // Nemotron's ends what it says before a call as it ends a turn: a reply
    // stopped there would never make the call.
    CHECK(ends(kSaidThenCalled) == (Runs{{}, {}}));
    // The way the chat writes gpt-oss's conversations ends them the same way.
    CHECK(detail::ends_written_by(detail::harmony_chat, detail::ends_of(kHarmony, "", "").within).empty());
}

TEST(a_stop_word_is_never_shown_by_halves_however_it_is_split) {
    const std::string              said = "Paris <b>is</b> it.<end_of_turn>\nWhat next?";
    const std::vector<std::string> words{"<end_of_turn>", "<|im_end|>"};
    // Every way of cutting it in three.
    for (std::size_t a = 0; a <= said.size(); ++a) {
        for (std::size_t b = a; b <= said.size(); ++b) {
            detail::Stops stops(words);
            std::string   shown;
            for (const std::string& piece : {said.substr(0, a), said.substr(a, b - a), said.substr(b)}) {
                shown += stops.feed(piece);
                CHECK(said.compare(0, shown.size(), shown) == 0);
                CHECK(shown.size() <= said.find("<end_of_turn>"));
            }
            CHECK(stops.met());
            CHECK_EQ(shown + stops.flush(), "Paris <b>is</b> it.");
        }
    }
    // What looked like the start of one and was not is all still there.
    const std::string almost = "a <end_of_turn and a <| too: <end_of_tur";
    detail::Stops     stops(words);
    std::string       shown;
    for (const char c : almost) {
        shown += stops.feed(std::string(1, c));
    }
    CHECK(!stops.met());
    CHECK_EQ(shown, "a <end_of_turn and a <| too: ");
    CHECK_EQ(shown + stops.flush(), almost);
    // With nothing to watch for, everything goes straight through.
    CHECK_EQ(detail::Stops().feed("<end_of_turn>"), "<end_of_turn>");
}

TEST(a_reply_that_writes_its_end_of_turn_out_ends_there) {
    if (!can_load()) {
        return;
    }
    // BharatGPT's: a template that ends a turn with a marker its vocabulary
    // has no token for. It writes the marker in pieces and then asks itself
    // the next question, which nobody is to see any of.
    ScriptedModel gemma;
    gemma.says          = {"Paris", ".", "<end", "_of", "_turn", ">\n", "And", " of", " Spain", "?"};
    gemma.chat_template = kGemma2Template;
    {
        const Scripted scripted(gemma, 2);
        if (scripted.model == nullptr) {
            return;
        }
        const std::vector<std::string> shown{"Paris", "."};
        CHECK(scripted.chatted() == shown);
        CHECK(scripted.opened() == shown);
        CHECK(scripted.batched() == shown);
        // A prompt that is no turn is continued for as long as it goes on.
        std::string raw;
        scripted.model->generate("The capital of France is", scripted.params,
                                 [&raw](std::string_view text) { raw += text; }, {});
        CHECK_EQ(raw, "Paris.<end_of_turn>\nAnd of Spain?");
    }
    // A model with no template is asked in ChatML, and ends its turns with
    // what it was shown.
    ScriptedModel bare;
    bare.says = {"Paris", ".", "<", "|im", "_end", "|>", "\n<|im", "_start", "|>user"};
    {
        const Scripted scripted(bare, 2);
        if (scripted.model != nullptr) {
            CHECK_EQ(joined(scripted.chatted()), "Paris.");
            CHECK_EQ(joined(scripted.opened()), "Paris.");
            CHECK_EQ(joined(scripted.batched()), "Paris.");
        }
    }
    // The marker as one token of a vocabulary that does not say it ends
    // anything, which prints as nothing: the run-on is all that showed.
    ScriptedModel token;
    token.says          = {"Paris", ".", "<|role_end|>", "And", " of", " Spain", "?"};
    token.special       = {"<|role_end|>"};
    token.chat_template = turns("<role>' + message['role'] + '</role>", "<|role_end|>", "<role>assistant</role>");
    {
        const Scripted scripted(token, 2);
        if (scripted.model != nullptr) {
            CHECK_EQ(joined(scripted.chatted()), "Paris.");
            CHECK_EQ(joined(scripted.opened()), "Paris.");
            CHECK_EQ(joined(scripted.batched()), "Paris.");
        }
    }
}

TEST(a_reply_about_an_end_of_turn_that_is_not_its_own_is_not_cut_off) {
    if (!can_load()) {
        return;
    }
    const auto all_of = [](const ScriptedModel& script, const std::string& whole) {
        const Scripted scripted(script, 2);
        if (scripted.model != nullptr) {
            CHECK_EQ(joined(scripted.chatted()), whole);
            CHECK_EQ(joined(scripted.opened()), whole);
            CHECK_EQ(joined(scripted.batched()), whole);
        }
    };
    // Another family's marker is a word like any other.
    ScriptedModel gemma;
    gemma.says          = {"ChatML", " ends", " with", " <|im", "_end", "|>", " there", "."};
    gemma.chat_template = kGemma2Template;
    all_of(gemma, "ChatML ends with <|im_end|> there.");
    // And its own, for a model that has it as a token: it would end its turn
    // with the token, so the letters of it are it writing about it.
    ScriptedModel chatml;
    chatml.says    = {"f'", "{role}", "<", "|im", "_end", "|>", "'", " it", " is", "."};
    chatml.knows   = {"<|im_end|>"};
    chatml.special = {"<|im_end|>"};
    all_of(chatml, "f'{role}<|im_end|>' it is.");
    // A marker that also closes the thinking, which the template keeps quiet
    // about and the vocabulary knows: it ends the turns that call elsewhere.
    ScriptedModel solar;
    solar.says          = {"<|think|>", "Hm", ".", "<|end|>", "<|begin|>", "assistant", "<|content|>", "Paris"};
    solar.special       = {"<|think|>", "<|end|>", "<|begin|>", "<|content|>", "<|calls|>", "<|flush|>"};
    solar.knows         = {"<|calls|>", "<|flush|>"};
    solar.chat_template = kClosedAlike;
    {
        const Scripted scripted(solar, 2);
        if (scripted.model != nullptr) {
            // llama.cpp prints that one marker as a word and the rest as
            // nothing. Where the thinking goes is not what is asked here.
            const std::string whole = "Hm.<|end|>assistantParis";
            CHECK_EQ(joined(scripted.chatted()), whole);
            CHECK_EQ(joined(scripted.opened()), whole);
            CHECK_EQ(joined(scripted.batched()), whole);
        }
    }
    // Half a marker, and then no more of it.
    ScriptedModel almost;
    almost.says          = {"a", " <end", "_of", " days"};
    almost.chat_template = kGemma2Template;
    all_of(almost, "a <end_of days");
}

TEST(an_end_of_turn_in_a_file_a_call_is_writing_is_text) {
    if (!can_load()) {
        return;
    }
    // A file about chat templates, written through a tool. The marker in it
    // is the file's, and the reply ends with the call. (The arguments are in
    // the order of the schema's keys, which nlohmann::json sorts, and the
    // grammar holds the model to that.)
    OpenChat asked;
    asked.messages = nlohmann::json::array({{{"role", "user"}, {"content", "Write it down."}}});
    asked.tools    = nlohmann::json::array(
        {{{"type", "function"},
          {"function",
           {{"name", "write_file"},
            {"description", "Write a file."},
            {"parameters",
             {{"type", "object"},
              {"properties", {{"path", {{"type", "string"}}}, {"content", {{"type", "string"}}}}},
              {"required", {"path", "content"}}}}}}}});
    ScriptedModel script;
    script.chat_template = kCalling;
    script.says = {"On", " it", ".", "\n<tool_call>\n", "{\"name\": \"write_file\", \"arguments\": ",
                   "{\"content\": \"Ends with ", "<end", "_of", "_turn", ">", "!\", \"path\": \"gemma.md\"}}",
                   "\n</tool_call>", "<end", "_of", "_turn", ">", "\n", "And", " more"};
    // The marker comes twice, so each token is told from its place, and the
    // place from how long the prompt is.
    script.after = 1;
    for (int pass = 0; pass < 2; ++pass) {
        const Scripted scripted(script);
        if (scripted.model == nullptr) {
            return;
        }
        asked.params = scripted.params;
        std::string  content;
        OpenChatSink sink;
        sink.on_delta = [&content](const OpenChatDelta& delta) { content += delta.content; };
        const OpenChatResult result = scripted.model->open_chat(asked, sink);
        if (pass == 0) {
            script.after = result.stats.prompt_tokens;
            continue;
        }
        CHECK_EQ(result.error, std::string());
        CHECK_EQ(format::trim(content), "On it.");
        CHECK_EQ(result.calls.size(), std::size_t{1});
        if (!result.calls.empty()) {
            CHECK_EQ(result.calls.front().name, "write_file");
            CHECK_EQ(result.calls.front().arguments,
                     "{\"content\": \"Ends with <end_of_turn>!\", \"path\": \"gemma.md\"}");
        }
    }
}

TEST(an_end_of_turn_in_json_that_has_to_be_whole_is_text) {
    if (!can_load()) {
        return;
    }
    // Held to a schema, a reply ends where its JSON does. The marker in a
    // string of it is the string's.
    ScriptedModel gemma;
    gemma.says          = {"{", "\"mark\"", ": \"", "<end", "_of", "_turn", ">", "\"", "}"};
    gemma.chat_template = kGemma2Template;
    const Scripted scripted(gemma);
    if (scripted.model != nullptr) {
        CHECK_EQ(joined(scripted.opened(R"({"type":"object"})")), "{\"mark\": \"<end_of_turn>\"}");
    }
}
