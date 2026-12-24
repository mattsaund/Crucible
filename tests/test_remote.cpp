// SPDX-License-Identifier: MIT
//
// A model that is somewhere else, as far as it can be tested from here.
//
// Nothing in this file opens a connection. What it pins down is the two
// translations that can be wrong with no network at all: a conversation into
// a request body, and a line of a stream back into text. A mistake in the
// first is a 400 from somebody else's server; a mistake in the second is an
// answer that silently loses its reasoning, its token counts, or the fact
// that the model declined.
#include "test_helpers.hpp"

#include <cmath>
#include <cstdint>
#include <limits>
#include <set>

#include <nlohmann/json.hpp>

#include "crucible/llm/prices.hpp"
#include "crucible/llm/remote_model.hpp"
#include "crucible/llm/spend.hpp"

namespace {

using crucible::ChatMessage;
using crucible::ChatRequest;
using crucible::ModelParams;
using crucible::remote::ModelFacts;
using crucible::remote::Quirks;
namespace wire = crucible::remote::detail;
using json = nlohmann::json;

std::vector<ChatMessage> conversation() {
    return {
        {"system", "You are the physics expert."},
        {"user", "Why is the sky blue?"},
        {"assistant", "Rayleigh scattering."},
        {"user", "And at sunset?"},
    };
}

json anthropic(const std::vector<ChatMessage>& messages, const ModelParams& params,
               const ModelFacts& facts = {}, const Quirks& quirks = {},
               std::string_view effort = {}) {
    const ChatRequest request{messages, params, effort};
    return json::parse(wire::anthropic_body("claude-opus-5-5", request, facts, quirks));
}

json openai(const std::vector<ChatMessage>& messages, const ModelParams& params,
            const Quirks& quirks = {}, const ModelFacts& facts = {}, std::string_view effort = {}) {
    const ChatRequest request{messages, params, effort};
    return json::parse(wire::openai_body("deepseek-chat", request, facts, quirks));
}

}  // namespace

// --- the Messages shape ----------------------------------------------------

TEST(a_claude_request_lifts_the_system_prompt_out_of_the_turns) {
    const json body = anthropic(conversation(), ModelParams{});
    CHECK_EQ(body["model"].get<std::string>(), std::string("claude-opus-5-5"));
    CHECK_EQ(body["system"].get<std::string>(), std::string("You are the physics expert."));
    CHECK_EQ(body["messages"].size(), std::size_t{3});
    CHECK_EQ(body["messages"][0]["role"].get<std::string>(), std::string("user"));
    CHECK_EQ(body["messages"][2]["content"].get<std::string>(), std::string("And at sunset?"));
    CHECK(body["stream"].get<bool>());
}

TEST(a_claude_request_never_carries_sampling_settings) {
    // The current models answer 400 to any of these, and the sliders they
    // come from are about a local model's logits.
    ModelParams params;
    params.temperature = 0.2f;
    params.top_p       = 0.5f;
    params.top_k       = 10;
    const json body = anthropic(conversation(), params);
    CHECK(!body.contains("temperature"));
    CHECK(!body.contains("top_p"));
    CHECK(!body.contains("top_k"));
}

TEST(an_unbounded_claude_reply_is_given_a_number_and_the_model_caps_it) {
    ModelParams unbounded;
    unbounded.max_tokens = -1;
    CHECK_EQ(anthropic(conversation(), unbounded)["max_tokens"].get<int>(),
             wire::kUnboundedReply);

    ModelFacts small;
    small.max_output = 8192;
    CHECK_EQ(anthropic(conversation(), unbounded, small)["max_tokens"].get<int>(), 8192);

    ModelParams explicit_limit;
    explicit_limit.max_tokens = 500;
    CHECK_EQ(anthropic(conversation(), explicit_limit, small)["max_tokens"].get<int>(), 500);
}

TEST(a_claude_request_only_asks_for_what_the_model_said_it_takes) {
    // With nothing known, the plainest request there is.
    const json plain = anthropic(conversation(), ModelParams{}, {}, {}, "high");
    CHECK(!plain.contains("thinking"));
    CHECK(!plain.contains("output_config"));
    CHECK(!plain.contains("fallbacks"));

    ModelFacts facts;
    facts.adaptive_thinking = true;
    facts.effort            = true;
    facts.server_fallback   = true;
    const json full = anthropic(conversation(), ModelParams{}, facts, {}, "high");
    CHECK_EQ(full["thinking"]["type"].get<std::string>(), std::string("adaptive"));
    CHECK_EQ(full["thinking"]["display"].get<std::string>(), std::string("summarized"));
    CHECK(!full["thinking"].contains("budget_tokens"));
    CHECK_EQ(full["output_config"]["effort"].get<std::string>(), std::string("high"));
    CHECK_EQ(full["fallbacks"].get<std::string>(), std::string("default"));
    CHECK_EQ(full["cache_control"]["type"].get<std::string>(), std::string("ephemeral"));

    // "none" is Crucible's word for not reasoning at all, and not one the
    // API has.
    CHECK(!anthropic(conversation(), ModelParams{}, facts, {}, "none").contains("output_config"));
}

TEST(a_quirk_removes_its_field_from_a_claude_request) {
    ModelFacts facts;
    facts.adaptive_thinking = true;
    facts.effort            = true;
    facts.server_fallback   = true;
    Quirks quirks;
    quirks.no_thinking      = true;
    quirks.no_effort        = true;
    quirks.no_fallbacks     = true;
    quirks.no_cache_control = true;
    const json body = anthropic(conversation(), ModelParams{}, facts, quirks, "low");
    CHECK(!body.contains("thinking"));
    CHECK(!body.contains("output_config"));
    CHECK(!body.contains("fallbacks"));
    CHECK(!body.contains("cache_control"));
}

TEST(claude_turns_alternate_even_when_the_history_does_not) {
    // A retried turn or a tool result leaves two user messages in a row, and
    // an empty assistant message is what a stopped reply looks like. Either
    // is a 400 if it is sent as it stands.
    const std::vector<ChatMessage> messages = {
        {"user", "first"},
        {"user", "second"},
        {"assistant", ""},
        {"user", "third"},
    };
    const json body = anthropic(messages, ModelParams{});
    CHECK_EQ(body["messages"].size(), std::size_t{1});
    CHECK_EQ(body["messages"][0]["content"].get<std::string>(),
             std::string("first\n\nsecond\n\nthird"));
    CHECK(!body.contains("system"));
}

TEST(a_reply_that_is_not_utf8_cannot_break_the_next_request) {
    // A character cut in half at a token boundary, sitting in the history.
    const std::vector<ChatMessage> messages = {{"user", std::string("caf\xC3")}};
    const std::string body =
        wire::anthropic_body("claude-opus-5-5", ChatRequest{messages, ModelParams{}, {}}, {}, {});
    CHECK(json::parse(body, nullptr, false).is_object());
}

// --- the chat-completions shape --------------------------------------------

TEST(a_picture_goes_to_claude_as_a_block_before_the_text_that_asks_about_it) {
    std::vector<ChatMessage> messages = conversation();
    messages.back().images = {{"image/png", "iVBORw0K"}};
    const json body = anthropic(messages, ModelParams{});
    const json& content = body["messages"][2]["content"];
    CHECK(content.is_array());
    CHECK_EQ(content.size(), std::size_t{2});
    CHECK_EQ(content[0]["type"].get<std::string>(), std::string("image"));
    CHECK_EQ(content[0]["source"]["type"].get<std::string>(), std::string("base64"));
    CHECK_EQ(content[0]["source"]["media_type"].get<std::string>(), std::string("image/png"));
    CHECK_EQ(content[0]["source"]["data"].get<std::string>(), std::string("iVBORw0K"));
    CHECK_EQ(content[1]["text"].get<std::string>(), std::string("And at sunset?"));
    // The turns without pictures are plain strings, as they always were.
    CHECK(body["messages"][0]["content"].is_string());
}

TEST(two_user_turns_in_a_row_with_a_picture_join_as_blocks) {
    const std::vector<ChatMessage> messages{
        {"user", "First."},
        {"user", "Second, with a picture.", {{"image/jpeg", "/9j/"}}},
    };
    const json body = anthropic(messages, ModelParams{});
    CHECK_EQ(body["messages"].size(), std::size_t{1});
    const json& content = body["messages"][0]["content"];
    CHECK_EQ(content.size(), std::size_t{3});
    CHECK_EQ(content[0]["text"].get<std::string>(), std::string("First."));
    CHECK_EQ(content[1]["type"].get<std::string>(), std::string("image"));
    CHECK_EQ(content[2]["text"].get<std::string>(), std::string("Second, with a picture."));
}

TEST(a_picture_goes_to_chat_completions_as_a_data_url) {
    std::vector<ChatMessage> messages = conversation();
    messages.back().images = {{"image/webp", "UklGR"}};
    const json body = openai(messages, ModelParams{});
    const json& content = body["messages"].back()["content"];
    CHECK(content.is_array());
    CHECK_EQ(content[0]["type"].get<std::string>(), std::string("text"));
    CHECK_EQ(content[0]["text"].get<std::string>(), std::string("And at sunset?"));
    CHECK_EQ(content[1]["type"].get<std::string>(), std::string("image_url"));
    CHECK_EQ(content[1]["image_url"]["url"].get<std::string>(), std::string("data:image/webp;base64,UklGR"));
}

TEST(a_provider_that_refuses_pictures_is_sent_the_text_and_told_why) {
    Quirks quirks;
    CHECK(wire::adapt(quirks, "openai", "image input is not supported - hint: provide the mmproj"));
    CHECK(quirks.no_images);
    std::vector<ChatMessage> messages = conversation();
    messages.back().images = {{"image/png", "iVBORw0K"}};
    const json body = openai(messages, ModelParams{}, quirks);
    const json& last = body["messages"].back()["content"];
    CHECK(last.is_string());
    CHECK_EQ(last.get<std::string>(),
             std::string("And at sunset?\n\n[The picture was not sent: the provider would not take it.]"));

    // And the same for Claude behind a gateway that will not take them.
    Quirks gateway;
    CHECK(wire::adapt(gateway, "anthropic", "messages.0.content.0.image: Extra inputs are not permitted"));
    const json claude = anthropic(messages, ModelParams{}, {}, gateway);
    CHECK(claude["messages"][2]["content"].is_string());
}

TEST(a_server_on_this_machine_is_always_told_how_long_a_reply_may_be) {
    // MLX's server stops at 512 tokens when it is not told otherwise, which
    // cuts a reply off mid-sentence; "until the model stops" is sent as a
    // number it will not reach. A provider is left to its own default.
    ModelParams unbounded;
    unbounded.max_tokens = -1;
    Quirks local;
    local.always_max_tokens = true;
    local.no_images         = true;
    const json body = openai(conversation(), unbounded, local);
    CHECK_EQ(body["max_tokens"].get<int>(), wire::kUnboundedReply);
    CHECK(!openai(conversation(), unbounded).contains("max_tokens"));
    ModelParams capped;
    capped.max_tokens = 300;
    CHECK_EQ(openai(conversation(), capped, local)["max_tokens"].get<int>(), 300);

    // The sampling a GGUF gets, a model on MLX's server gets too; a provider
    // would refuse the fields it does not know.
    local.local_sampling = true;
    const json sampled = openai(conversation(), ModelParams{}, local);
    CHECK_EQ(sampled["top_k"].get<int>(), 40);
    CHECK(sampled["min_p"].get<double>() > 0.049 && sampled["min_p"].get<double>() < 0.051);
    CHECK(sampled["repetition_penalty"].get<double>() > 1.049 && sampled["repetition_penalty"].get<double>() < 1.051);
    CHECK_EQ(sampled["repetition_context_size"].get<int>(), 64);
    const json provider = openai(conversation(), ModelParams{});
    CHECK(!provider.contains("top_k") && !provider.contains("repetition_penalty"));
    CHECK(!provider.contains("seed") && !sampled.contains("seed"));

    // One that draws the same lots every time is told where to start, by a
    // number that fits whether or not it is read with a sign.
    local.same_lots = true;
    std::set<std::int64_t> seeds;
    for (int i = 0; i < 8; ++i) {
        seeds.insert(openai(conversation(), ModelParams{}, local)["seed"].get<std::int64_t>());
    }
    CHECK(seeds.size() > 1);
    CHECK(*seeds.begin() >= 0 && *seeds.rbegin() <= std::numeric_limits<std::int32_t>::max());
}

TEST(what_a_model_thought_and_did_not_show_is_in_the_time_it_took) {
    // Everything shown: from its first word to the end.
    CHECK(wire::writing_ms(5000, 1000, 100, 0, 90) == 1000);
    CHECK(wire::writing_ms(5000, 1000, -1, 0, 90) == 1000);
    // A quarter shown in a second is four seconds of writing.
    CHECK(wire::writing_ms(5000, 1000, 100, 75, 20) == 4000);
    // Never more than there was.
    CHECK(wire::writing_ms(3000, 1000, 100, 75, 20) == 3000);
    // Too little shown to go by, or nothing: all of it.
    CHECK(wire::writing_ms(5000, 5, 100, 97, 3) == 5000);
    CHECK(wire::writing_ms(5000, 0, 100, 100, 0) == 5000);
    CHECK(wire::writing_ms(5000, 0, 0, 0, 0) == 0);
    // "Paris" and the end come together, which is no speed at all.
    CHECK(wire::writing_ms(5000, 1.5, 2, 0, 1) == 0);
}

TEST(a_reply_handed_over_whole_was_written_before_it_was_seen) {
    // KoboldCpp keeps gpt-oss's thinking and its answer until both are there,
    // which was 700 tokens a second. A call that comes whole is the same.
    CHECK(wire::writing_ms(600, 50, 76, 0, 3) == 600);
    CHECK(wire::writing_ms(272, 0.7, 22, 0, 2) == 272);
    // With the thinking before it shown as it came, the clock was running.
    CHECK(wire::writing_ms(4600, 4500, 540, 0, 40) == 4500);
    // A short one that came a token at a time.
    CHECK(wire::writing_ms(300, 90, 12, 0, 4) == 90);
    // The thinking counted and not shown, and then a call in one piece.
    CHECK(wire::writing_ms(5000, 1, 130, 100, 1) == 5000);
}

TEST(what_a_server_leaves_on_the_name_of_a_call_is_not_part_of_it) {
    // An expert's tools are text, in the order they were written, and those
    // of a program that asks this one for an answer are what it sent.
    OpenChat asked;
    asked.tools_text = R"([{"type":"function","function":{"name":"write_file"}},
                           {"type":"function","function":{"name":"to_json"}}])";
    OpenChat sent;
    sent.tools = json::parse(asked.tools_text);
    for (const OpenChat& one : {asked, sent}) {
        for (const char* name : {"write_file", "write_filejson", "write_fileJSON", "functions.write_file",
                                 "functions.write_filejson", "write_file<|channel|>commentary", "write_filecommentary json",
                                 "write_file <|constrain|>json", "write_filecode"}) {
            CHECK_EQ(wire::function_called(name, one), std::string("write_file"));
        }
        CHECK_EQ(wire::function_called("to_json", one), std::string("to_json"));
        CHECK_EQ(wire::function_called("to_jsonjson", one), std::string("to_json"));
        // One that is not on offer is what the model called it.
        for (const char* name : {"read_file", "write_files", "write_file_json", "functions.read_filejson", "json", ""}) {
            CHECK_EQ(wire::function_called(name, one), std::string(name));
        }
    }
    CHECK_EQ(wire::function_called("write_filejson", OpenChat{}), std::string("write_filejson"));
}

TEST(a_server_that_could_not_read_a_reply_is_told_from_one_that_would_not_be_asked) {
    CHECK(wire::gave_up_on_reply("The model produced output that does not match the expected peg-native format"));
    CHECK(wire::gave_up_on_reply("error parsing tool call: raw='{\"path\": }', err=invalid character '}'"));
    CHECK(wire::gave_up_on_reply("invalid tool call arguments for \"write_file\": invalid character 'x'"));
    CHECK(!wire::gave_up_on_reply("tools is not supported in this version"));
    CHECK(!wire::gave_up_on_reply("Requested tokens (9000) exceed context window of 8192"));
    CHECK(!wire::gave_up_on_reply(""));
}

TEST(a_picture_counts_toward_the_token_estimate) {
    std::vector<ChatMessage> messages = conversation();
    const int without = wire::estimate_tokens(messages);
    messages.back().images = {{"image/png", "x"}};
    CHECK(wire::estimate_tokens(messages) >= without + 1500);

    // As a picture, and not as the text it is sent as.
    OpenChat asked;
    asked.messages = json::array({json{{"role", "user"}, {"content", "What is this?"}}});
    const int plain = wire::estimate_offered(asked);
    asked.messages[0]["content"] =
        json::array({json{{"type", "text"}, {"text", "What is this?"}},
                     json{{"type", "image_url"}, {"image_url", {{"url", "data:image/png;base64," + std::string(300000, 'A')}}}}});
    CHECK(wire::estimate_offered(asked) >= plain + 1500);
    CHECK(wire::estimate_offered(asked) <= plain + 2000);
}

TEST(a_chat_completions_request_keeps_the_system_message_in_line) {
    ModelParams params;
    params.temperature = 0.25f;
    params.max_tokens  = 300;
    const json body = openai(conversation(), params);
    CHECK_EQ(body["model"].get<std::string>(), std::string("deepseek-chat"));
    CHECK_EQ(body["messages"].size(), std::size_t{4});
    CHECK_EQ(body["messages"][0]["role"].get<std::string>(), std::string("system"));
    CHECK(body["stream"].get<bool>());
    CHECK(body["stream_options"]["include_usage"].get<bool>());
    CHECK_EQ(body["max_tokens"].get<int>(), 300);
    CHECK(body["temperature"].get<double>() > 0.24 && body["temperature"].get<double>() < 0.26);
}

TEST(only_a_provider_that_takes_an_effort_is_sent_one) {
    // Gemini's door: the effort becomes the model's thinking level.
    ModelFacts gemini;
    gemini.effort = true;
    CHECK_EQ(openai(conversation(), ModelParams{}, {}, gemini, "high")["reasoning_effort"].get<std::string>(),
             std::string("high"));
    // Left to the model, or a word the field does not have.
    CHECK(!openai(conversation(), ModelParams{}, {}, gemini, "").contains("reasoning_effort"));
    CHECK(!openai(conversation(), ModelParams{}, {}, gemini, "none").contains("reasoning_effort"));
    // Everybody else, whom a field it does not know is a 400.
    CHECK(!openai(conversation(), ModelParams{}, {}, {}, "high").contains("reasoning_effort"));

    // A model there that does not think says so, and is not sent one again.
    Quirks quirks;
    CHECK(wire::adapt(quirks, "openai", "Thinking is not enabled for models/gemma-3-27b-it"));
    CHECK(quirks.no_effort);
    CHECK(!openai(conversation(), ModelParams{}, quirks, gemini, "high").contains("reasoning_effort"));
}

TEST(an_unbounded_chat_completions_reply_names_no_limit) {
    ModelParams params;
    params.max_tokens = -1;
    const json body = openai(conversation(), params);
    CHECK(!body.contains("max_tokens"));
    CHECK(!body.contains("max_completion_tokens"));
}

TEST(tools_go_to_a_server_in_the_order_they_were_written) {
    crucible::OpenChat offered;
    offered.messages = json::parse(R"([{"role": "system", "content": "Be brief."},
        {"role": "user", "content": [{"type": "text", "text": "What is this?"}, {"type": "media_marker"}]},
        {"role": "assistant", "content": "", "tool_calls": [{"id": "c1", "type": "function",
            "function": {"name": "write_file", "arguments": "{\"path\": \"a\"}"}}]},
        {"role": "tool", "tool_call_id": "c1", "content": "Wrote a"}])");
    offered.tools_text = R"([{"type":"function","function":{"name":"write_file","parameters":{"type":"object",)"
                         R"("properties":{"path":{"type":"string"},"content":{"type":"string"}}}}}])";
    offered.parallel_tool_calls = false;
    const std::vector<ChatMessage> none;
    const ModelParams              params;
    const ChatRequest              request{none, params, ""};
    const auto                     body = [&](const Quirks& quirks = {}) {
        return wire::openai_body("served", request, {}, quirks, {}, &offered);
    };
    // The path before the contents, which is not the order of the alphabet.
    CHECK(body().find(offered.tools_text) != std::string::npos);
    json asked = json::parse(body());
    CHECK_EQ(asked["tools"].size(), std::size_t{1});
    CHECK_EQ(asked["tool_choice"], json("auto"));
    CHECK_EQ(asked["parallel_tool_calls"], json(false));
    // The conversation as it is, calls and what came of them, but for the
    // picture, which is a line that says there was one.
    CHECK_EQ(asked["messages"].size(), std::size_t{4});
    CHECK_EQ(asked["messages"][1]["content"], json("What is this?\n\n[A picture this model was not sent]"));
    CHECK_EQ(asked["messages"][2], offered.messages[2]);
    CHECK_EQ(asked["messages"][3], offered.messages[3]);

    // One it must call is named, unless the server has said it cannot be.
    offered.must_call = "write_file";
    asked             = json::parse(body());
    CHECK_EQ(asked["tool_choice"]["function"]["name"], json("write_file"));
    Quirks quirks;
    quirks.no_named_tool = true;
    asked                = json::parse(body(quirks));
    CHECK_EQ(asked["tool_choice"], json("auto"));

    // Nothing is said of tools in a round that is offered none.
    offered.tool_choice = "none";
    asked               = json::parse(body());
    CHECK(!asked.contains("tools") && !asked.contains("tool_choice") && !asked.contains("parallel_tool_calls"));
    offered.tool_choice = "auto";
    offered.tools_text.clear();
    CHECK(!json::parse(body()).contains("tools"));
}

TEST(a_prompt_that_does_not_fit_is_known_in_every_servers_words) {
    // As each of them says it of 4599 tokens for a context of 2048.
    for (const char* said : {
             "request (4599 tokens) exceeds the available context size (2048 tokens), try increasing it",
             "the prompt does not fit in the context window",
             "Sequence 3 with 4599 tokens exceeds the total KV cache capacity of 2048 tokens.",
             "The prompt has 4599 tokens, but the model takes at most 2048, prompt and answer (`--max-model-len`).",
             "Prompt length 4597 exceeds the available context size of 2048 tokens (this model's maximum context length)",
             "litert_lm._ffi.LiteRtLmError: RESOURCE_EXHAUSTED: Input token ids are too long. Exceeding the maximum "
             "number of tokens allowed: 4599 >= 2048",
             "This model's maximum context length is 2048 tokens. However, your prompt contains at least 2049 input "
             "tokens, which exceeds this limit even without any output tokens.",
             "Requested token count exceeds the model's maximum context length. You requested a total of 3009 tokens: "
             "1109 tokens from the input messages and 1900 tokens for the completion.",
             "Input length (4579) must be smaller than the model context length (2048).",
             "The prompt is 4599 tokens long, and the context length is 2048",
             // And as the providers do.
             "prompt is too long: 208310 tokens > 200000 maximum",
             "This model's maximum prompt length is 131072 but the request contains 204800 tokens.",
             "Please reduce the length of the messages or completion.",
             "The input token count (1200000) exceeds the maximum number of tokens allowed (1048576).",
             "Prompt is too long: 9101 tokens exceeds the configured maximum context length of 8192 tokens.",
         }) {
        if (!wire::over_context(said)) {
            harness::report_failure(__FILE__, __LINE__, std::string("not known to be too long: ") + said);
        }
    }
    CHECK(!wire::over_context("This model does not support tools"));
    CHECK(!wire::over_context("max_tokens must be at least 1"));
    CHECK(!wire::over_context(""));
    // Names that have the words in them: MAX, of fields it does not know.
    CHECK(!wire::over_context("1 validation error for CreateChatCompletionRequest\nrepetition_context_size\n"
                              "  Extra inputs are not permitted [type=extra_forbidden, input_value=64, input_type=int]"));

    CHECK_EQ(wire::largest_number("request (4599 tokens) exceeds the available context size (2048 tokens)"), 4599);
    CHECK_EQ(wire::largest_number("Input length (4579) must be smaller than the model context length (2048)."), 4579);
    CHECK_EQ(wire::largest_number("the prompt does not fit in the context window"), 0);
    CHECK_EQ(wire::largest_number("at 99999999999999999999999"), 1'000'000'000);

    // Two of them say so in a stream that began as if all were well, one as an
    // object and one as text.
    CHECK_EQ(wire::parse_openai(R"({"error":{"message":"Sequence 3 with 4599 tokens exceeds","code":null}})").error,
             std::string("Sequence 3 with 4599 tokens exceeds"));
    CHECK_EQ(wire::parse_openai(R"({"error": "Input token ids are too long."})").error,
             std::string("Input token ids are too long."));
}

TEST(only_a_server_that_takes_no_tools_is_not_offered_them_again) {
    for (const char* said : {"registry.ollama.ai/library/gemma3:270m does not support tools", "tools param requires --jinja flag",
                             "\"auto\" tool choice requires --enable-auto-tool-choice and --tool-call-parser to be set",
                             "Please launch the api_server with --tool-call-parser if you want to use tool.",
                             "This model takes no tools: they are not supported here"}) {
        CHECK(wire::takes_no_tools(said));
    }
    // These are about what was asked, and the next request asks something else.
    for (const char* said : {"Conversation roles must alternate (chat template)", "invalid arguments in a tool call",
                             "tool_choice names no tool that was offered", "images are not supported", ""}) {
        CHECK(!wire::takes_no_tools(said));
    }
}

TEST(a_quirk_reshapes_a_chat_completions_request) {
    ModelParams params;
    params.max_tokens = 300;
    Quirks quirks;
    quirks.completion_tokens = true;
    quirks.no_sampling       = true;
    quirks.no_stream_usage   = true;
    const json body = openai(conversation(), params, quirks);
    CHECK(!body.contains("max_tokens"));
    CHECK_EQ(body["max_completion_tokens"].get<int>(), 300);
    CHECK(!body.contains("temperature"));
    CHECK(!body.contains("top_p"));
    CHECK(!body.contains("stream_options"));
}

// --- reading a Messages stream ---------------------------------------------

TEST(a_claude_stream_yields_text_reasoning_and_usage) {
    CHECK_EQ(wire::parse_anthropic(
                 R"({"type":"content_block_delta","index":1,"delta":{"type":"text_delta","text":"Hello"}})")
                 .text,
             std::string("Hello"));
    CHECK_EQ(wire::parse_anthropic(
                 R"({"type":"content_block_delta","index":0,"delta":{"type":"thinking_delta","thinking":"Hmm"}})")
                 .reasoning,
             std::string("Hmm"));

    const auto start = wire::parse_anthropic(
        R"({"type":"message_start","message":{"usage":{"input_tokens":12,"cache_read_input_tokens":300,"cache_creation_input_tokens":8}}})");
    CHECK_EQ(start.input_tokens, 320);

    const auto end = wire::parse_anthropic(
        R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":41}})");
    CHECK_EQ(end.stop, std::string("end_turn"));
    CHECK_EQ(end.output_tokens, 41);

    CHECK(wire::parse_anthropic(R"({"type":"message_stop"})").done);

    // A thinking block starts empty, and its summary comes only when the
    // thinking is done; the reply's time is counted from the start all the
    // same, or its rate came out at twenty thousand tokens a second.
    const auto thinking = wire::parse_anthropic(
        R"({"type":"content_block_start","index":0,"content_block":{"type":"thinking","thinking":""}})");
    CHECK(thinking.begun);
    CHECK(thinking.reasoning.empty());
    CHECK(!start.begun);
}

TEST(a_claude_stream_says_when_the_model_declined_and_why) {
    const auto event = wire::parse_anthropic(
        R"({"type":"message_delta","delta":{"stop_reason":"refusal","stop_details":{"type":"refusal","category":"cyber","explanation":"not something I can help with"}},"usage":{"output_tokens":3}})");
    CHECK_EQ(event.stop, std::string("refusal"));
    CHECK_EQ(event.detail, std::string("cyber: not something I can help with"));

    // The details are optional, and null is one of the ways they are absent.
    const auto bare = wire::parse_anthropic(
        R"({"type":"message_delta","delta":{"stop_reason":"refusal","stop_details":null}})");
    CHECK_EQ(bare.stop, std::string("refusal"));
    CHECK(bare.detail.empty());
}

TEST(a_claude_stream_says_when_another_model_answered) {
    const auto event = wire::parse_anthropic(
        R"({"type":"content_block_start","index":1,"content_block":{"type":"fallback","from":{"model":"claude-fable-5-1"},"to":{"model":"claude-opus-5-5"}}})");
    CHECK_EQ(event.declined, std::string("claude-fable-5-1"));
    CHECK_EQ(event.takes_over, std::string("claude-opus-5-5"));
    CHECK(event.text.empty());

    // The last delta says who ran and what each used, the one that declined
    // as a message and the one that answered as a fallback_message.
    const auto end = wire::parse_anthropic(R"({"type":"message_delta",
        "delta":{"stop_reason":"end_turn","stop_details":null},
        "usage":{"output_tokens":264,"iterations":[
            {"type":"message","model":"claude-fable-5-1","input_tokens":535,"output_tokens":0,
             "cache_read_input_tokens":0,"cache_creation_input_tokens":0},
            {"type":"fallback_message","model":"claude-opus-5-5","input_tokens":412,"output_tokens":264,
             "cache_read_input_tokens":100,"cache_creation_input_tokens":7}]}})");
    CHECK_EQ(end.attempts.size(), std::size_t{2});
    if (end.attempts.size() == 2) {
        CHECK(!end.attempts[0].fallback);
        CHECK_EQ(end.attempts[0].input_tokens, 535);
        CHECK(end.attempts[1].fallback);
        CHECK_EQ(end.attempts[1].model, std::string("claude-opus-5-5"));
        CHECK_EQ(end.attempts[1].output_tokens, 264);
        CHECK_EQ(end.attempts[1].cache_read, 100);
        CHECK_EQ(end.attempts[1].cache_write, 7);
    }
    // A list with no fallback in it is not a hand-over, whatever else it holds.
    CHECK(wire::parse_anthropic(R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},
        "usage":{"output_tokens":5,"iterations":[{"type":"message","model":"m","input_tokens":3}]}})")
              .attempts.empty());

    // A refusal the API could not hand on names a model to ask instead.
    const auto busy = wire::parse_anthropic(R"({"type":"message_delta","delta":{"stop_reason":"refusal",
        "stop_details":{"type":"refusal","category":"cyber","explanation":null,
                        "recommended_model":"claude-opus-4-8"}}})");
    CHECK_EQ(busy.detail, std::string("cyber"));
    CHECK_EQ(busy.recommended, std::string("claude-opus-4-8"));
}

TEST(a_claude_stream_error_is_an_error) {
    const auto event = wire::parse_anthropic(
        R"({"type":"error","error":{"type":"overloaded_error","message":"Overloaded"}})");
    CHECK_EQ(event.error, std::string("Overloaded"));
}

TEST(a_stream_line_that_is_not_json_is_nothing_rather_than_a_crash) {
    CHECK(wire::parse_anthropic("not json").text.empty());
    CHECK(wire::parse_anthropic("[1,2,3]").text.empty());
    CHECK(wire::parse_anthropic(R"({"type":"content_block_delta","delta":"oops"})").text.empty());
    CHECK(wire::parse_openai("{").text.empty());
    CHECK(wire::parse_openai(R"({"choices":"oops"})").text.empty());
}

// --- reading a chat-completions stream -------------------------------------

TEST(a_chat_completions_stream_yields_text_and_ends_on_done) {
    const auto piece = wire::parse_openai(
        R"({"choices":[{"index":0,"delta":{"content":"Hi"},"finish_reason":null}]})");
    CHECK_EQ(piece.text, std::string("Hi"));
    CHECK(piece.stop.empty());

    const auto last = wire::parse_openai(
        R"({"choices":[{"index":0,"delta":{},"finish_reason":"length"}]})");
    CHECK_EQ(last.stop, std::string("length"));

    CHECK(wire::parse_openai(" [DONE] ").done);
}

TEST(a_chat_completions_stream_finds_reasoning_under_either_name) {
    CHECK_EQ(wire::parse_openai(
                 R"({"choices":[{"delta":{"reasoning_content":"thinking","content":null}}]})")
                 .reasoning,
             std::string("thinking"));
    CHECK_EQ(wire::parse_openai(R"({"choices":[{"delta":{"reasoning":"also"}}]})").reasoning,
             std::string("also"));
}

TEST(a_chat_completions_stream_reports_usage_from_the_chunk_with_no_choices) {
    const auto event = wire::parse_openai(
        R"({"choices":[],"usage":{"prompt_tokens":25,"completion_tokens":7,"total_tokens":32}})");
    CHECK_EQ(event.input_tokens, 25);
    CHECK_EQ(event.output_tokens, 7);
    CHECK_EQ(event.thought, -1);
    CHECK_EQ(wire::parse_openai(R"({"choices":[],"usage":{"prompt_tokens":25,"completion_tokens":70,
        "completion_tokens_details":{"reasoning_tokens":61}}})").thought, 61);
}

TEST(a_call_is_read_in_every_shape_a_server_sends_one) {
    // Its name first and its arguments in pieces, as OpenAI does.
    const auto first = wire::parse_openai(R"({"choices":[{"delta":{"tool_calls":[{"index":1,"id":"c9","type":"function",
        "function":{"name":"read_file","arguments":""}}]}}]})");
    CHECK_EQ(first.calls.size(), std::size_t{1});
    if (!first.calls.empty()) {
        CHECK_EQ(first.calls[0].index, 1);
        CHECK_EQ(first.calls[0].id, std::string("c9"));
        CHECK_EQ(first.calls[0].name, std::string("read_file"));
        CHECK(first.calls[0].arguments.empty());
    }
    const auto more = wire::parse_openai(
        R"({"choices":[{"delta":{"tool_calls":[{"index":1,"function":{"arguments":"{\"pa"}}]}}]})");
    CHECK(more.calls.size() == 1 && more.calls[0].name.empty() && more.calls[0].arguments == "{\"pa");
    // Whole, two at once and not numbered, with the arguments as they are.
    const auto whole = wire::parse_openai(R"({"choices":[{"delta":{"content":null,"tool_calls":[
        {"id":"a","function":{"name":"one","arguments":{"path":"x"}}},
        {"id":"b","function":{"name":"two","arguments":"{}"}}]},"finish_reason":"tool_calls"}]})");
    CHECK_EQ(whole.calls.size(), std::size_t{2});
    if (whole.calls.size() == 2) {
        CHECK_EQ(whole.calls[0].arguments, std::string(R"({"path":"x"})"));
        CHECK_EQ(whole.calls[1].index, 1);
    }
    CHECK_EQ(whole.stop, std::string("tool_calls"));
    // And with an answer that did not stream.
    const auto answered = wire::parse_reply("openai", R"({"choices":[{"message":{"content":null,
        "tool_calls":[{"id":"a","type":"function","function":{"name":"one","arguments":"{}"}}]},"finish_reason":"tool_calls"}]})");
    CHECK(answered.size() == 1 && answered[0].calls.size() == 1 && answered[0].calls[0].name == "one");
}

TEST(a_chat_completions_refusal_is_read_in_both_its_shapes) {
    // OpenAI's models decline in a field of their own, a piece at a time.
    const auto piece = wire::parse_openai(
        R"({"choices":[{"index":0,"delta":{"content":null,"refusal":"I can't help"},"finish_reason":null}]})");
    CHECK_EQ(piece.refusal, std::string("I can't help"));
    CHECK(piece.text.empty());
    // A filter in front of the model says so in the finish reason instead.
    const auto filtered = wire::parse_openai(
        R"({"choices":[{"index":0,"delta":{},"finish_reason":"content_filter"}]})");
    CHECK(wire::withheld(filtered.stop));
    CHECK(wire::withheld("refusal"));
    CHECK(!wire::withheld("stop"));
    CHECK(!wire::withheld("length"));
    CHECK(!wire::withheld("end_turn"));
    // OpenRouter's word for a provider that broke off is an error, not a refusal.
    const auto broke = wire::parse_openai(
        R"({"error":{"code":"server_error","message":"Provider disconnected"},"choices":[{"delta":{"content":""},"finish_reason":"error"}]})");
    CHECK_EQ(broke.error, std::string("Provider disconnected"));
}

TEST(a_reply_that_came_whole_is_read_as_its_stream_would_have_been) {
    // Chat completions, from a server that did not stream: a refusal...
    const auto refused = wire::parse_reply("openai", R"({"object":"chat.completion","choices":[{"index":0,
        "message":{"role":"assistant","content":null,"refusal":"I'm sorry, I cannot assist with that request."},
        "finish_reason":"stop"}],"usage":{"prompt_tokens":9,"completion_tokens":11}})");
    CHECK_EQ(refused.size(), std::size_t{1});
    if (!refused.empty()) {
        CHECK_EQ(refused[0].refusal, std::string("I'm sorry, I cannot assist with that request."));
        CHECK_EQ(refused[0].input_tokens, 9);
        CHECK(refused[0].done);
    }
    // ...and an answer, with its reasoning.
    const auto answered = wire::parse_reply("openai", R"({"choices":[{"message":{"content":"42.",
        "reasoning_content":"Six sevens."},"finish_reason":"stop"}]})");
    CHECK(answered.size() == 1 && answered[0].text == "42." && answered[0].reasoning == "Six sevens.");
    CHECK(wire::parse_reply("openai", R"({"object":"list","data":[]})").empty());
    CHECK(wire::parse_reply("openai", "<html>Bad gateway</html>").empty());

    // A Messages reply that fell back: the hand-over first, then the answer.
    const auto fell_back = wire::parse_reply("anthropic", R"({"id":"msg_1","type":"message",
        "role":"assistant","model":"claude-opus-4-8",
        "content":[{"type":"fallback","from":{"model":"claude-fable-5"},"to":{"model":"claude-opus-4-8"}},
                   {"type":"text","text":"Hi! How can I help you today?"}],
        "stop_reason":"end_turn","stop_details":null,
        "usage":{"input_tokens":412,"output_tokens":264,"cache_read_input_tokens":0,
                 "cache_creation_input_tokens":0,"iterations":[
            {"type":"message","model":"claude-fable-5","input_tokens":535,"output_tokens":0},
            {"type":"fallback_message","model":"claude-opus-4-8","input_tokens":412,"output_tokens":264}]}})");
    std::string text;
    std::string declined;
    std::string stop;
    std::size_t attempts = 0;
    for (const auto& event : fell_back) {
        text += event.text;
        declined += event.declined;
        stop = event.stop.empty() ? stop : event.stop;
        attempts += event.attempts.size();
    }
    CHECK_EQ(text, std::string("Hi! How can I help you today?"));
    CHECK_EQ(declined, std::string("claude-fable-5"));
    CHECK_EQ(stop, std::string("end_turn"));
    CHECK_EQ(attempts, std::size_t{2});

    // A Messages refusal, which has no content at all.
    const auto declined_whole = wire::parse_reply("anthropic", R"({"type":"message","model":"claude-fable-5",
        "content":[],"stop_reason":"refusal","stop_details":{"type":"refusal","category":"cyber",
        "explanation":"This request was declined because it could enable cyber harm."},
        "usage":{"input_tokens":412,"output_tokens":0}})");
    CHECK(!declined_whole.empty());
    if (!declined_whole.empty()) {
        CHECK_EQ(declined_whole.back().stop, std::string("refusal"));
        CHECK_EQ(declined_whole.back().detail,
                 std::string("cyber: This request was declined because it could enable cyber harm."));
    }
    CHECK(wire::parse_reply("anthropic", R"({"type":"error","error":{"message":"x"}})").empty());
}

// --- learning what a provider takes ----------------------------------------

TEST(a_server_here_that_takes_no_field_it_does_not_know_is_asked_without) {
    ModelParams params;
    Quirks      quirks;
    quirks.local_sampling = true;
    json sent = openai(conversation(), params, quirks);
    for (const char* field : {"top_k", "min_p", "repetition_penalty", "repeat_penalty", "repeat_last_n", "repetition_context_size"}) {
        CHECK(sent.contains(field));
    }
    // MAX: the penalty by one name, and no window for it.
    const char* const names = "3 validation errors for CreateChatCompletionRequest\nrepeat_last_n\n  Extra inputs are not "
                              "permitted [type=extra_forbidden, input_value=64, input_type=int]\nrepeat_penalty\n  Extra inputs "
                              "are not permitted\nrepetition_context_size\n  Extra inputs are not permitted";
    CHECK(wire::adapt(quirks, "openai", names));
    CHECK(quirks.one_penalty && quirks.local_sampling);
    CHECK(!wire::adapt(quirks, "openai", names));
    sent = openai(conversation(), params, quirks);
    CHECK(sent.contains("repetition_penalty") && sent.contains("top_k") && sent.contains("min_p"));
    CHECK(!sent.contains("repeat_penalty") && !sent.contains("repeat_last_n") && !sent.contains("repetition_context_size"));
    // One that has no such settings at all.
    CHECK(wire::adapt(quirks, "openai", "Unexpected fields in the request: {'min_p', 'repetition_penalty', 'top_k'}"));
    CHECK(!quirks.local_sampling);
    sent = openai(conversation(), params, quirks);
    CHECK(sent.contains("temperature") && !sent.contains("repetition_penalty") && !sent.contains("top_k"));
    // A value it does not take is the user's to put right.
    Quirks other;
    other.local_sampling = true;
    CHECK(!wire::adapt(other, "openai", "top_k must be 0 (disable), or at least 1, got -7."));
    CHECK(other.local_sampling && !other.one_penalty);
}

TEST(a_refused_field_is_learned_once) {
    Quirks quirks;
    CHECK(wire::adapt(quirks, "openai",
                        "Unsupported parameter: 'max_tokens' is not supported with this model. "
                        "Use 'max_completion_tokens' instead."));
    CHECK(quirks.completion_tokens);
    // The same complaint again changes nothing, which is what stops a retry
    // loop.
    CHECK(!wire::adapt(quirks, "openai", "Unsupported parameter: 'max_tokens'"));

    CHECK(wire::adapt(quirks, "openai",
                        "Unsupported value: 'temperature' does not support 0.7 with this model."));
    CHECK(quirks.no_sampling);
    CHECK(wire::adapt(quirks, "openai", "Unrecognized request argument: stream_options"));
    CHECK(quirks.no_stream_usage);
}

TEST(a_complaint_about_something_else_teaches_nothing) {
    Quirks quirks;
    CHECK(!wire::adapt(quirks, "openai", "The model `gpt-9` does not exist"));
    CHECK(!wire::adapt(quirks, "anthropic", "messages: at least one message is required"));
}

TEST(a_gateway_that_rejects_a_claude_field_is_remembered) {
    Quirks quirks;
    CHECK(wire::adapt(quirks, "anthropic", "fallbacks: Extra inputs are not permitted"));
    CHECK(quirks.no_fallbacks);
    CHECK(wire::adapt(quirks, "anthropic", "thinking.type: Input should be 'enabled'"));
    CHECK(quirks.no_thinking);
    CHECK(wire::adapt(quirks, "anthropic", "output_config: Extra inputs are not permitted"));
    CHECK(quirks.no_effort);
    CHECK(wire::adapt(quirks, "anthropic", "cache_control: Extra inputs are not permitted"));
    CHECK(quirks.no_cache_control);
}

// --- what a provider says about itself -------------------------------------

TEST(an_error_sentence_is_found_wherever_the_provider_put_it) {
    CHECK_EQ(wire::error_message(
                 R"({"type":"error","error":{"type":"authentication_error","message":"invalid x-api-key"}})"),
             std::string("invalid x-api-key"));
    CHECK_EQ(wire::error_message(R"({"error":{"message":"Incorrect API key","code":"invalid_api_key"}})"),
             std::string("Incorrect API key"));
    CHECK_EQ(wire::error_message(R"([{"error":{"code":400,"message":"API key not valid"}}])"),
             std::string("API key not valid"));
    CHECK_EQ(wire::error_message(R"({"success":false,"errors":[{"code":10000,"message":"Authentication error"}]})"),
             std::string("Authentication error"));
    CHECK_EQ(wire::error_message(R"({"error":"model not found"})"), std::string("model not found"));
    CHECK_EQ(wire::error_message("<html>\nBad gateway</html>"),
             std::string("<html> Bad gateway</html>"));
}

TEST(a_models_entry_says_what_the_model_takes) {
    const ModelFacts facts = wire::facts_from_model(R"({
        "id": "claude-opus-5-5",
        "max_input_tokens": 1000000,
        "max_tokens": 128000,
        "capabilities": {
            "effort": {"supported": true},
            "thinking": {"supported": true, "types": {"adaptive": {"supported": true},
                                                      "enabled": {"supported": false}}}
        },
        "allowed_fallback_models": ["claude-opus-5"]
    })");
    CHECK_EQ(facts.context_tokens, 1000000);
    CHECK_EQ(facts.max_output, 128000);
    CHECK(facts.adaptive_thinking);
    CHECK(facts.effort);
    CHECK(facts.server_fallback);

    // An older model, or a gateway's idea of the same document.
    const ModelFacts bare = wire::facts_from_model(R"({"id":"claude-haiku-4-5","max_tokens":64000})");
    CHECK(!bare.adaptive_thinking);
    CHECK(!bare.effort);
    CHECK(!bare.server_fallback);
    CHECK_EQ(bare.context_tokens, 0);
}

TEST(a_model_listing_is_read_in_every_shape_it_comes_in) {
    const auto standard = wire::model_ids(
        R"({"data":[{"id":"gpt-5","object":"model"},{"id":"gpt-4.1"},{"id":"gpt-5"}]})");
    CHECK_EQ(standard.size(), std::size_t{2});
    CHECK_EQ(standard[0], std::string("gpt-4.1"));

    // Gemini prefixes; the request wants the bare name.
    const auto gemini = wire::model_ids(R"({"data":[{"id":"models/gemini-2.5-pro"}]})");
    CHECK_EQ(gemini.size(), std::size_t{1});
    CHECK_EQ(gemini[0], std::string("gemini-2.5-pro"));

    const auto ollama = wire::model_ids(R"({"models":[{"name":"qwen3:8b"}]})");
    CHECK_EQ(ollama.size(), std::size_t{1});
    CHECK_EQ(ollama[0], std::string("qwen3:8b"));

    CHECK(wire::model_ids("<html>").empty());
    CHECK(wire::model_ids(R"({"data":"nope"})").empty());
}

TEST(a_listing_says_how_long_a_context_is_in_each_providers_words) {
    const auto context = [](std::string_view body, std::string_view model) {
        return wire::facts_from_listing(body, model).context_tokens;
    };
    // OpenRouter, among everything else it says about each model.
    CHECK_EQ(context(R"({"data":[
                 {"id":"openai/gpt-4o","context_length":128000,"top_provider":{"context_length":128000}},
                 {"id":"qwen/qwen3-235b-a22b","context_length":40960,"pricing":{"prompt":"0"}}]})",
                     "qwen/qwen3-235b-a22b"),
             40960);
    CHECK_EQ(context(R"({"object":"list","data":[{"id":"llama-3.3-70b-versatile","object":"model",
                         "context_window":131072,"max_completion_tokens":32768}]})",
                     "llama-3.3-70b-versatile"),
             131072);
    // Mistral, asked for by the alias a seat is more likely to name.
    CHECK_EQ(context(R"({"data":[{"id":"mistral-large-2411","aliases":["mistral-large-latest"],
                         "max_context_length":131072}]})",
                     "mistral-large-latest"),
             131072);
    // Together sends the list bare.
    CHECK_EQ(context(R"([{"id":"moonshotai/Kimi-K2-Instruct","type":"chat","context_length":131072}])",
                     "moonshotai/Kimi-K2-Instruct"),
             131072);
    // Gemini's own entry for the one model asked about.
    CHECK_EQ(context(R"({"name":"models/gemini-2.5-flash","inputTokenLimit":1048576,"outputTokenLimit":65536})",
                     "gemini-2.5-flash"),
             1048576);

    // A listing that does not say, or does not list the model, says nothing.
    CHECK_EQ(context(R"({"data":[{"id":"gpt-4.1","object":"model","owned_by":"system"}]})", "gpt-4.1"), 0);
    CHECK_EQ(context(R"({"data":[{"id":"other","context_length":8192}]})", "gpt-4.1"), 0);
    CHECK_EQ(context("<html>", "gpt-4.1"), 0);
}

TEST(a_model_whose_provider_will_not_say_is_known_by_name_or_not_at_all) {
    CHECK_EQ(wire::known_context("gpt-4.1-mini"), 1047576);
    CHECK_EQ(wire::known_context("openai/gpt-4o"), 128000);
    CHECK_EQ(wire::known_context("gpt-5.1"), 272000);
    CHECK_EQ(wire::known_context("gpt-5-chat-latest"), 128000);
    CHECK_EQ(wire::known_context("deepseek-reasoner"), 128000);
    CHECK_EQ(wire::known_context("deepseek-v4-pro"), 1000000);
    CHECK_EQ(wire::known_context("models/gemini-2.5-pro"), 1048576);
    // A newer model comes before the family it would fall into.
    CHECK_EQ(wire::known_context("gpt-5.5"), 922000);
    CHECK_EQ(wire::known_context("gpt-5.4-mini-2026-03-17"), 272000);
    CHECK_EQ(wire::known_context("gpt-6-astra"), 922000);
    CHECK_EQ(wire::known_context("claude-haiku-5-5"), 1000000);
    CHECK_EQ(wire::known_context("anthropic/claude-sonnet-4.6"), 1000000);
    CHECK_EQ(wire::known_context("claude-haiku-4-5-20251001"), 200000);
    CHECK_EQ(wire::known_context("anthropic/claude-opus-4.5"), 200000);
    CHECK_EQ(wire::known_context("claude-opus-4-1-20250805"), 200000);
    CHECK_EQ(wire::known_context("claude-sonnet-4-20250514"), 200000);
    CHECK_EQ(wire::known_context("claude-opus-4-8"), 1000000);
    CHECK_EQ(wire::known_context("anthropic/claude-opus-5.6"), 1000000);
    CHECK_EQ(wire::known_context("grok-4.7"), 500000);
    CHECK_EQ(wire::known_context("grok-4.3-latest"), 1000000);
    // A retired name, answered now by the model that replaced it.
    CHECK_EQ(wire::known_context("grok-4-fast-reasoning"), 1000000);
    CHECK_EQ(wire::known_context("grok-code-fast-1"), 256000);
    CHECK_EQ(wire::known_context("kimi-k3.1-pro"), 1048576);
    // Only the whole of a part of the name: o10 is not o1.
    CHECK_EQ(wire::known_context("o10-preview"), 0);
    // An open model runs with whatever context its server gave it.
    CHECK_EQ(wire::known_context("qwen3:8b"), 0);
    CHECK_EQ(wire::known_context(""), 0);
}

TEST(a_models_facts_are_asked_of_whoever_says_them) {
    crucible::Provider anthropic;
    anthropic.kind = "anthropic";
    CHECK_EQ(wire::facts_url(anthropic, "claude-opus-5-5"),
             std::string("https://api.anthropic.com/v1/models/claude-opus-5-5"));
    // Gemini's door lists no sizes; its own API beside it does.
    crucible::Provider gemini;
    gemini.base_url = "https://generativelanguage.googleapis.com/v1beta/openai/";
    CHECK_EQ(wire::facts_url(gemini, "gemini-2.5-flash"),
             std::string("https://generativelanguage.googleapis.com/v1beta/models/gemini-2.5-flash"));
    crucible::Provider openrouter;
    openrouter.base_url = "https://openrouter.ai/api/v1";
    CHECK_EQ(wire::facts_url(openrouter, "openai/gpt-4o"), std::string("https://openrouter.ai/api/v1/models"));
}

TEST(a_token_estimate_errs_high) {
    // Dropping history that would have fit costs a little context. Sending
    // more than fits costs the whole request.
    struct Text {
        const char* once;
        int         least, most;   // what the tokenizers of Qwen 3, Gemma 4, LFM2.5, Llama 3.2 and ERNIE 4.5 make of it said a hundred times
    };
    const Text texts[] = {
        {"The river runs past the old mill and on to the sea. ", 1301, 1301},
        {"    for (std::size_t i = 0; i < words.size(); ++i) {\n        total += words[i].length();\n    }\n", 3100, 3700},
        {"{\"path\": \"src/app.js\", \"line\": 12, \"text\": \"const total = 0;\"}\n", 2500, 2900},
        {"123.45,678.90\n", 800, 1401},
        {"9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08\n", 4400, 6001},
        {"Der Fluss flie\xC3\x9Ft an der alten M\xC3\xBChle vorbei und weiter bis zum Meer. ", 1601, 2201},
        {"\xE6\xB2\xB3\xE6\xB0\xB4\xE6\xB5\x81\xE8\xBF\x87\xE6\x97\xA7\xE7\xA3\xA8\xE5\x9D\x8A\xEF\xBC\x8C"
         "\xE4\xB8\x80\xE7\x9B\xB4\xE6\xB5\x81\xE5\x90\x91\xE5\xA4\xA7\xE6\xB5\xB7\xE3\x80\x82", 1100, 1500},
    };
    for (const Text& text : texts) {
        std::string often;
        for (int i = 0; i < 100; ++i) {
            often += text.once;
        }
        const int guess = wire::estimate_text(often);
        CHECK(guess >= std::max(text.least, text.most * 9 / 10));
        CHECK(guess <= text.most * 5 / 4);
    }
    CHECK(wire::estimate_tokens({{"user", std::string(3000, 'a')}}) >= 600);
    CHECK(wire::estimate_tokens({}) > 0);
    CHECK_EQ(wire::estimate_text(""), 0);
}

// --- the hub ---------------------------------------------------------------

TEST(a_seat_pointing_at_a_provider_that_is_not_there_says_so) {
    crucible::remote::Hub hub;
    crucible::Config config;
    hub.adopt(config);

    ModelParams params;
    params.provider = "nowhere";
    params.model    = "some-model";
    std::string error;
    CHECK(hub.model(params, error) == nullptr);
    CHECK(error.find("nowhere") != std::string::npos);
}

TEST(a_hub_hands_back_the_same_model_until_the_providers_change) {
    crucible::remote::Hub hub;
    crucible::Config config;
    crucible::Provider provider;
    provider.id       = "local";
    provider.kind     = "openai";
    provider.base_url = "http://127.0.0.1:9/v1";
    config.providers.push_back(provider);
    hub.adopt(config);

    ModelParams params;
    params.provider = "local";
    params.model    = "tiny";
    std::string error;
    crucible::ChatModel* first = hub.model(params, error);
    CHECK(first != nullptr);
    // An open model behind somebody's server writes <think> as it would here.
    CHECK(first->reasons_inline());
    CHECK_EQ(first->context_size(), wire::kAssumedContext);
    // One known by name is known when its provider cannot be asked.
    ModelParams known = params;
    known.model = "gpt-4.1";
    CHECK_EQ(hub.model(known, error)->context_size(), 1047576);

    // A change that is not about the provider keeps what was learned.
    config.routing.min_confidence = 0.9F;
    hub.adopt(config);
    CHECK(hub.model(params, error) == first);

    // Stopping when nothing is running is not an error.
    hub.interrupt();
}

// ---------------------------------------------------------------------------
// What the frontier models were asked, and what it cost
// ---------------------------------------------------------------------------

TEST(a_cached_prompt_is_counted_apart_from_a_fresh_one) {
    // Billed apart -- a cached read costs about a tenth of a fresh one -- so
    // counted apart, while the prompt's whole size still says how full the
    // context is.
    const auto start = wire::parse_anthropic(
        R"({"type":"message_start","message":{"usage":{"input_tokens":120,"cache_read_input_tokens":9000,"cache_creation_input_tokens":800}}})");
    CHECK_EQ(start.input_tokens, 9920);
    CHECK_EQ(start.cache_read, 9000);
    CHECK_EQ(start.cache_write, 800);
    const auto openai = wire::parse_openai(
        R"({"choices":[],"usage":{"prompt_tokens":5000,"completion_tokens":40,"prompt_tokens_details":{"cached_tokens":4096}}})");
    CHECK_EQ(openai.input_tokens, 5000);
    CHECK_EQ(openai.cache_read, 4096);
    CHECK_EQ(openai.output_tokens, 40);
}

TEST(a_providers_rate_limits_are_read_from_its_headers) {
    using crucible::util::http::Header;
    const auto anthropic = crucible::spend::limits_from(
        {{"anthropic-ratelimit-requests-limit", "50"}, {"anthropic-ratelimit-requests-remaining", "49"},
         {"anthropic-ratelimit-requests-reset", "2026-10-10T05:00:00Z"},
         {"anthropic-ratelimit-input-tokens-limit", "30000"}, {"anthropic-ratelimit-input-tokens-remaining", "21000"}});
    CHECK_EQ(anthropic.size(), std::size_t{2});
    CHECK_EQ(anthropic[0].what, std::string("requests"));
    CHECK_EQ(anthropic[0].remaining, std::int64_t{49});
    CHECK_EQ(anthropic[0].resets, std::string("2026-10-10T05:00:00Z"));
    CHECK_EQ(anthropic[1].what, std::string("input tokens"));
    const auto openai = crucible::spend::limits_from(
        {{"x-ratelimit-limit-tokens", "800000"}, {"x-ratelimit-remaining-tokens", "799000"},
         {"x-ratelimit-reset-tokens", "6m0s"}});
    CHECK_EQ(openai.size(), std::size_t{1});
    CHECK_EQ(openai[0].limit, std::int64_t{800000});
    // A provider that says nothing, or says something that is not a number.
    CHECK(crucible::spend::limits_from({{"content-type", "text/event-stream"}}).empty());
    CHECK(crucible::spend::limits_from({{"x-ratelimit-limit-tokens", "lots"},
                                        {"x-ratelimit-remaining-tokens", "1"}}).empty());
}

TEST(the_months_spending_outlasts_a_restart) {
    TempDir dir;
    const auto file = dir.path() / "spend.json";
    crucible::Provider provider;
    provider.id   = "anthropic";
    provider.name = "Anthropic";
    provider.kind = "anthropic";
    crucible::spend::Tokens used;
    used.input    = 100;
    used.output   = 20;
    used.requests = 1;
    {
        crucible::spend::Ledger ledger(file);
        ledger.record(provider, "claude-x", used, 100, 200000, {});
        ledger.record(provider, "claude-x", used, 300, 0, {{"x-ratelimit-limit-requests", "10"},
                                                            {"x-ratelimit-remaining-requests", "8"}});
        const auto models = ledger.models();
        CHECK_EQ(models.size(), std::size_t{1});
        CHECK_EQ(models[0].session.input, std::uint64_t{200});
        CHECK_EQ(models[0].session.requests, std::uint64_t{2});
        CHECK_EQ(models[0].prompt, 300);
        CHECK_EQ(models[0].context, 200000);
        CHECK_EQ(models[0].limits.size(), std::size_t{1});
    }
    // Started again: the month is still counted, the session starts at nothing.
    crucible::spend::Ledger again(file);
    const auto models = again.models();
    CHECK_EQ(models.size(), std::size_t{1});
    CHECK_EQ(models[0].month.output, std::uint64_t{40});
    CHECK_EQ(models[0].session.requests, std::uint64_t{0});
}

TEST(a_model_is_priced_from_the_list_however_it_is_spelled) {
    namespace prices = crucible::prices;
    const prices::detail::List list = prices::detail::reduce(R"({
        "sample_spec": {"input_cost_per_token": 0, "output_cost_per_token": 0},
        "claude-opus-4-5": {"litellm_provider": "anthropic", "mode": "chat",
            "input_cost_per_token": 5e-06, "output_cost_per_token": 2.5e-05,
            "cache_read_input_token_cost": 5e-07, "cache_creation_input_token_cost": 6.25e-06},
        "gpt-4o": {"litellm_provider": "openai", "mode": "chat",
            "input_cost_per_token": 2.5e-06, "output_cost_per_token": 1e-05},
        "gemini/gemini-2.5-pro": {"litellm_provider": "gemini", "mode": "chat",
            "input_cost_per_token": 1.25e-06, "output_cost_per_token": 1e-05},
        "text-embedding-3-small": {"litellm_provider": "openai", "mode": "embedding",
            "input_cost_per_token": 2e-08, "output_cost_per_token": 0}
    })");
    CHECK(list.count("text-embedding-3-small") == 0);
    // As it is named, with a date on the end, and with its provider in front.
    CHECK(prices::detail::lookup(list, "https://api.anthropic.com", "claude-opus-4-5").has_value());
    CHECK(prices::detail::lookup(list, "https://api.anthropic.com", "claude-opus-4-5-20251101").has_value());
    CHECK(prices::detail::lookup(list, "https://api.anthropic.com/v1", "claude-opus-4.5").has_value());
    CHECK(prices::detail::lookup(list, "https://generativelanguage.googleapis.com/v1beta/openai",
                                 "gemini-2.5-pro").has_value());
    // The same name at somebody else's address is not the same price, and a
    // server on your own network costs nothing to ask.
    CHECK(!prices::detail::lookup(list, "https://api.groq.com/openai/v1", "gpt-4o").has_value());
    CHECK(!prices::detail::lookup(list, "http://192.168.1.20:8080/v1", "gpt-4o").has_value());
    CHECK(prices::detail::provider_for("http://localhost:11434/v1").empty());

    // A cached read at its own price, and output at its own.
    const auto opus = prices::detail::lookup(list, "https://api.anthropic.com", "claude-opus-4-5");
    crucible::spend::Tokens tokens;
    tokens.input      = 1000000;
    tokens.cache_read = 1000000;
    tokens.output     = 100000;
    CHECK(opus && std::abs(prices::cost(tokens, *opus) - (5.0 + 0.5 + 2.5)) < 1e-9);
}

