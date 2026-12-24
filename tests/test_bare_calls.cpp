// SPDX-License-Identifier: MIT
//
// Replies of a model whose calls have no mark, Llama 3's. A brace in one is the
// start of a call only where a function's name follows it.
#include "test_helpers.hpp"

#include <regex>

#include "crucible/llm/bare_calls.hpp"
#include "crucible/llm/open_chat.hpp"
#include "runner_stand_in.hpp"
#include "scripted_model.hpp"

namespace {

using json = nlohmann::json;

const std::vector<std::string> kFunctions{"read_file", "write_file", "run_command", "git", "github"};

/// What the parser is given of `reply`, which comes `size` bytes at a time.
std::string given(const std::string& reply, std::size_t size = 1) {
    BareCalls   calls("name", kFunctions);
    std::string out;
    for (std::size_t at = 0; at < reply.size(); at += size) {
        out += calls.feed(std::string_view(reply).substr(at, size));
    }
    return out + calls.flush();
}

const std::string kCall = R"({"name": "read_file", "parameters": {"path": "a.py", "of": {"a": {}}}})";

/// Words with braces in them, each of which was where a reply ended.
const std::vector<std::string> kWords{
    "Here's an example: `person = {\"name\": \"John\", \"age\": 30}`.",
    "```c\nint main() {\n    return 0;\n}\n```\n",
    "```css\np { color: red; }\n```",
    "$$\\boxed{\\text{Jupiter}}$$",
    "{\"name\": \"react-app\", \"version\": \"1.0.0\"}",
    "{\"type\": \"object\", \"properties\": {}}",
    "{\n  \"kind\": \"cat\",\n  \"name\": \"Whiskers\"\n}",
    "{}", "{{ name }}", "{", "{\"", "{\"name", "{\"name\": \"", "{\"name\": \"re", "a {\"type\": \"function\"",
};

}  // namespace

TEST(a_brace_that_opens_no_call_is_put_away_and_put_back) {
    for (const std::string& words : kWords) {
        for (std::size_t size = 1; size <= words.size(); ++size) {
            const std::string away = given(words, size);
            CHECK(away.find('{') == std::string::npos);
            CHECK_EQ(BareCalls::put_back(away), words);
        }
    }
    // The braces of a call are its own, and so are any after it.
    for (const std::string& before : {std::string(), std::string("Let me look.\n\n"), std::string("Not { this }: ")}) {
        for (const std::size_t size : {std::size_t{1}, std::size_t{3}, std::size_t{200}}) {
            const std::string away = given(before + kCall, size);
            CHECK(away.ends_with(kCall));
            CHECK_EQ(BareCalls::put_back(away), before + kCall);
        }
    }
    // Written another way, and with the name not quite right.
    for (const char* call : {"{ \"name\" : \"readfile\", \"parameters\": {}}", "{\n    \"name\": \"write\", \"parameters\": {}}",
                             "{\"name\":\"github\",\"parameters\":{}}", "{\"type\": \"function\", \"name\": \"read_file\"}",
                             "{\n    \"type\": \"function\",\n    \"name\": \"read_file\"}"}) {
        CHECK_EQ(given(call), std::string(call));
    }
}

TEST(a_bare_call_is_read_as_it_is_written_and_its_words_are_words) {
    // What comes of `reply`, `size` bytes at a time: the words, and a line for
    // each call.
    const auto read = [](const std::string& reply, std::size_t size) {
        BareCallReader        reader(kFunctions);
        std::string           words;
        std::vector<ToolCall> calls;
        const auto            take = [&](const std::vector<OpenChatDelta>& deltas) {
            for (const OpenChatDelta& delta : deltas) {
                words += delta.content;
                if (delta.call >= 0) {
                    calls.resize(static_cast<std::size_t>(delta.call) + 1);
                    calls.back().id += delta.tool.id;
                    calls.back().name += delta.tool.name;
                    calls.back().arguments += delta.tool.arguments;
                }
            }
        };
        for (std::size_t at = 0; at < reply.size(); at += size) {
            take(reader.feed(std::string_view(reply).substr(at, size)));
        }
        take(reader.flush());
        for (const ToolCall& call : calls) {
            CHECK(call.id.starts_with("call_"));
            words += "|" + call.name + call.arguments;
        }
        return words;
    };
    const std::string arguments = R"({"path": "a.py", "of": {"a": {}}})";
    const std::string tricky    = R"({"path": "a.js", "content": "f = \"}\\\"; {\n"})";
    const std::vector<std::pair<std::string, std::string>> replies{
        {kCall, "|read_file" + arguments},
        {"Let me look { here }.\n\n" + kCall + "\n\nIt says {hello}.", "Let me look { here }.\n\n|read_file" + arguments},
        {kCall + "; " + kCall + "\n" + kCall, "|read_file" + arguments + "|read_file" + arguments + "|read_file" + arguments},
        {"{\n  \"type\": \"function\",\n  \"function\": {\n    \"name\": \"write_file\",\n    \"parameters\": " + tricky + "\n  }\n}",
         "|write_file" + tricky},
        {R"({"type":"function","name":"readfile","arguments":{}})", "|readfile{}"},
        // Cut off in the middle, by the longest reply there may be.
        {kCall.substr(0, 60), "|read_file" + kCall.substr(36, 24)},
        {kCall.substr(0, 30), kCall.substr(0, 30)},
        // Of nothing on offer, or with nothing to call it with.
        {R"({"name": "report", "parameters": {"text": "call"}})", R"({"name": "report", "parameters": {"text": "call"}})"},
        {R"({"name": "read_file"} and {"name": "git", "stars": 5})", R"({"name": "read_file"} and {"name": "git", "stars": 5})"},
    };
    for (const auto& [reply, becomes] : replies) {
        for (const std::size_t size : {std::size_t{1}, std::size_t{2}, std::size_t{7}, std::size_t{500}}) {
            CHECK_EQ(read(reply, size), becomes);
        }
    }
    for (const std::string& words : kWords) {
        for (std::size_t size = 1; size <= words.size(); ++size) {
            CHECK_EQ(read(words, size), words);
        }
    }
    // Words are handed on as they come, and only what may be a call waits.
    BareCallReader reader(kFunctions);
    CHECK_EQ(reader.feed("An example: ").size(), std::size_t{1});
    CHECK(reader.feed("{\"").empty());
    CHECK_EQ(reader.feed("age\": 5").size(), std::size_t{2});

    const std::string told = BareCallReader::told(R"([{"type":"function","function":{"name":"read_file","parameters":{}}}])");
    CHECK(told.starts_with("You have access to the following functions."));
    CHECK(told.ends_with("Do not use variables.\n\n{\n    \"type\": \"function\",\n    \"function\": {\n        \"name\": "
                         "\"read_file\",\n        \"parameters\": {}\n    }\n}\n\n"));
}

TEST(the_grammar_of_a_bare_call_waits_for_a_functions_name) {
    const std::regex waits(BareCalls("name", kFunctions).pattern());
    CHECK(std::regex_search("Let me look.\n\n" + kCall, waits));
    CHECK(std::regex_search(std::string("{\n    \"name\": \"write"), waits));
    CHECK(std::regex_search(std::string("{\"type\": \"function\","), waits));
    for (const std::string& words : kWords) {
        CHECK(!std::regex_search(words, waits));
    }
    // More room than the grammar takes, which would be the end of the reply.
    CHECK(!std::regex_search(std::string("{   \"name\": \"read_file\""), waits));

    CHECK_EQ(BareCalls::field_in("\\{\\s*\"name\"\\s*:"), std::string("name"));
    CHECK_EQ(BareCalls::field_in("\\{\\s*\"function\\.name\"\\s*:"), std::string("function.name"));
    for (const char* other : {"", "<tool_call>", "\\{\\s*", "[\\s\\S]*\"name\"", "\\{\""}) {
        CHECK_EQ(BareCalls::field_in(other), std::string());
    }

    CHECK(detail::calls_are_bare(kBareToolTemplate));
    CHECK(detail::speaks_tools(kBareToolTemplate));
    for (const char* other : {kToolTemplate, "{{ messages[0].content }}", "", "{% if %}"}) {
        CHECK(!detail::calls_are_bare(other));
    }
}

MODEL_TEST(a_reply_with_a_brace_in_it_is_shown_whole) {
    // By the model itself, through llama.cpp's parser and its grammar.
    const auto said = [](const std::vector<std::string>& reply) {
        ScriptedModel script;
        script.says          = reply;
        script.chat_template = kBareToolTemplate;
        const Scripted scripted(script, /*sequences=*/4);
        OpenChatResult result;
        std::string    shown;
        std::size_t    pieces = 0;
        if (scripted.model == nullptr) {
            return std::tuple{result, shown, pieces};
        }
        OpenChat asked;
        asked.messages = json::array({json{{"role", "system"}, {"content", "Be brief."}}, json{{"role", "user"}, {"content", "Hi"}}});
        asked.tools    = json::parse(R"([{"type": "function", "function": {"name": "read_file", "description": "Read a file",
            "parameters": {"type": "object", "properties": {"path": {"type": "string"}}, "required": ["path"]}}}])");
        asked.params   = scripted.params;
        OpenChatSink sink;
        sink.on_delta = [&](const OpenChatDelta& delta) {
            shown += delta.content;
            pieces += delta.content.empty() ? 0 : 1;
        };
        result = scripted.model->open_chat(asked, sink);
        return std::tuple{result, shown, pieces};
    };
    const auto [words, shown, pieces] = said({"An", " example", ":", " person", " = {\"", "name", "\":", " \"John", "\"}", ", see", "?"});
    CHECK_EQ(words.error, std::string());
    CHECK(words.calls.empty());
    CHECK_EQ(shown, std::string("An example: person = {\"name\": \"John\"}, see?"));
    CHECK(pieces >= 6);   // as it comes, and not at the end

    const auto [call, before, some] = said({"Look", "ing.", "\n{\"", "name", "\":", " \"read", "_file", "\",", " \"parameters", "\": ", "{\"path", "\": \"", "a.py", "\"}}"});
    CHECK_EQ(call.error, std::string());
    CHECK_EQ(call.calls.size(), std::size_t{1});
    if (call.calls.size() == 1) {
        CHECK_EQ(call.calls[0].name, std::string("read_file"));
        CHECK(json::parse(call.calls[0].arguments, nullptr, false) == json({{"path", "a.py"}}));
    }
    CHECK(before.find('{') == std::string::npos);
    CHECK(before.starts_with("Looking."));
}
