// SPDX-License-Identifier: MIT
//
// gpt-oss's replies with a header it got wrong. What it says after one is it
// thinking, never the answer, and the answer or the call it gets round to
// after that is still read.
#include "test_helpers.hpp"

#include "crucible/llm/harmony.hpp"
#include "crucible/llm/open_chat.hpp"
#include "crucible/util/format.hpp"
#include "scripted_model.hpp"

namespace {

using json   = nlohmann::json;
using Tokens = std::vector<std::string>;

const std::string kStart     = "<|start|>";
const std::string kEnd       = "<|end|>";
const std::string kMessage   = "<|message|>";
const std::string kChannel   = "<|channel|>";
const std::string kConstrain = "<|constrain|>";

/// A message as gpt-oss writes one, after the "<|start|>assistant" the prompt
/// or the message before it ends with.
Tokens thinks(const Tokens& words) {
    Tokens out{kChannel, "analysis", kMessage};
    out.insert(out.end(), words.begin(), words.end());
    return out;
}

Tokens answers(const Tokens& words) {
    Tokens out{kChannel, "final", kMessage};
    out.insert(out.end(), words.begin(), words.end());
    return out;
}

/// `next` after `first`, each a message.
Tokens then(Tokens first, const Tokens& next) {
    first.insert(first.end(), {kEnd, kStart, "assistant"});
    first.insert(first.end(), next.begin(), next.end());
    return first;
}

/// The header a build ended on, and some of what came after it.
const Tokens kLost{" to", "=", "??", "commentary", "?", " Let's", " check", " the", " page"};

/// A call's arguments, in two tokens.
const Tokens kPath{"{\"path\":", " \"a.py\"}"};

Tokens with_path(Tokens header) {
    header.push_back(kMessage);
    header.insert(header.end(), kPath.begin(), kPath.end());
    return header;
}

/// What is read of `reply` by llama.cpp's parser, with one function offered.
std::string parsed(const Tokens& reply, bool lines = false) {
    HarmonyReader reader;
    reader.parser    = true;
    reader.functions = {"read_file"};
    reader.lines     = lines;
    HarmonyMessages messages(reader);
    std::string     out;
    for (const std::string& token : reply) {
        out += messages.feed(token);
        if (messages.over()) {
            break;
        }
    }
    return out + messages.flush();
}

/// And on the path without it: what is thinking, and what a person is shown.
ResponseFilter::Piece filtered(const Tokens& reply) {
    HarmonyMessages       messages;
    ResponseFilter        filter;
    ResponseFilter::Piece all;
    const auto            read = [&](const ResponseFilter::Piece& piece) {
        all.reasoning += piece.reasoning;
        all.answer += piece.answer;
    };
    for (const std::string& token : reply) {
        read(filter.feed(messages.feed(token)));
        if (messages.over()) {
            break;
        }
    }
    read(filter.feed(messages.flush()));
    read(filter.flush());
    return all;
}

const std::string kThinks  = "<|channel|>analysis<|message|>";
const std::string kAnswers = "<|channel|>final<|message|>";
const std::string kNext    = "<|end|><|start|>assistant";
const std::string kCalls   = " to=functions.read_file<|channel|>commentary <|constrain|>json<|message|>";

/// gpt-oss's template, with what these cases do not need taken out of it.
constexpr const char* kHarmonyTemplate =
    "{%- for message in messages -%}"
    "{{- '<|start|>' + message['role'] -}}"
    "{%- if message['role'] == 'assistant' -%}{{- '<|channel|>final' -}}{%- endif -%}"
    "{{- '<|message|>' + message['content'] + '<|end|>' -}}"
    "{%- endfor -%}"
    "{%- if add_generation_prompt -%}{{- '<|start|>assistant' -}}{%- endif -%}";

/// A reply as it was handed on, whichever way it was asked for.
struct Got {
    std::string           thinking;
    std::string           answer;
    std::vector<ToolCall> calls;
    int                   prompt = 0;
};

Got asked_through_its_template(const Scripted& scripted, bool offered, bool lines = false) {
    OpenChat asked;
    asked.messages    = json::array({{{"role", "user"}, {"content", "Is there a monthly page?"}}});
    asked.params      = scripted.params;
    asked.reads_lines = lines;
    if (offered) {
        asked.tools = json::array(
            {{{"type", "function"},
              {"function",
               {{"name", "read_file"},
                {"description", "Read a file."},
                {"parameters",
                 {{"type", "object"}, {"properties", {{"path", {{"type", "string"}}}}}, {"required", {"path"}}}}}}}});
    }
    Got          got;
    OpenChatSink sink;
    sink.on_delta = [&got](const OpenChatDelta& delta) {
        got.thinking += delta.reasoning;
        got.answer += delta.content;
    };
    const OpenChatResult result = scripted.model->open_chat(asked, sink);
    CHECK_EQ(result.error, std::string());
    CHECK(!result.stats.hit_limit);
    got.calls  = result.calls;
    got.prompt = result.stats.prompt_tokens;
    return got;
}

/// The way of a model with no tools in its template: `batch` as the Bench asks.
Got asked_plainly(const Scripted& scripted, bool batch) {
    const std::vector<ChatMessage> messages{{"user", "Is there a monthly page?"}};
    Got                            got;
    ResponseFilter                 filter;
    const auto                     read = [&](const ResponseFilter::Piece& piece) {
        got.thinking += piece.reasoning;
        got.answer += piece.answer;
    };
    ChatSink sink;
    sink.on_text = [&](std::string_view text) { read(filter.feed(text)); };
    ChatResult result;
    if (batch) {
        BatchChat side_by_side(*scripted.model, 2);
        result = side_by_side.chat(messages, scripted.params, sink);
    } else {
        result = scripted.model->chat(ChatRequest{messages, scripted.params, ""}, sink);
    }
    read(filter.flush());
    CHECK(result.error.empty());
    CHECK(!result.stats.hit_limit);
    got.prompt = result.stats.prompt_tokens;
    return got;
}

/// `reply` from a model that says exactly it, asked by `ask`. The markers come
/// more than once in one, so each token is told from its place, and the place
/// from how long the prompt is, which the first of the two is asked for.
template <typename Ask>
std::optional<Got> got_from(const Tokens& reply, const Ask& ask) {
    ScriptedModel script;
    script.says          = reply;
    script.chat_template = kHarmonyTemplate;
    script.special       = {kStart, kEnd, kMessage, kChannel, kConstrain, "<|return|>", "<|call|>"};
    script.knows         = {kStart, kEnd, kMessage, kChannel, kConstrain, "<|return|>", "<|call|>"};
    script.after         = 1;
    for (int pass = 0; pass < 2; ++pass) {
        const Scripted scripted(script, 2);
        if (scripted.model == nullptr) {
            return std::nullopt;
        }
        const Got got = ask(scripted);
        if (pass == 1) {
            return got;
        }
        script.after = got.prompt;
    }
    return std::nullopt;
}

}  // namespace

TEST(a_harmony_reply_with_good_headers_is_read_as_it_was_written) {
    const Tokens reply = then(thinks({"Look", " first", "."}), answers({"Hello", " there", "."}));
    CHECK_EQ(parsed(reply), kThinks + "Look first." + kNext + kAnswers + "Hello there.");
    CHECK_EQ(filtered(reply).reasoning, "Look first.");
    CHECK_EQ(filtered(reply).answer, "Hello there.");

    // As it comes: only the headers wait to be whole.
    HarmonyMessages messages;
    Tokens          handed;
    for (const std::string& token : reply) {
        if (const std::string now = messages.feed(token); !now.empty()) {
            handed.push_back(now);
        }
    }
    CHECK(handed == (Tokens{kThinks, "Look", " first", ".", kEnd, "<|start|>assistant", kAnswers, "Hello", " there", "."}));

    // What is said on commentary on the way to a call, and the call.
    const Tokens said{kChannel, "commentary", kMessage, "I'll", " read", " it", "."};
    const Tokens call = with_path({kChannel, "commentary", " to", "=", "functions", ".read_file", " ", kConstrain, "json"});
    CHECK_EQ(parsed(then(said, call)),
             "<|channel|>commentary<|message|>I'll read it." + kNext + kCalls + "{\"path\": \"a.py\"}");
    CHECK_EQ(filtered(then(said, call)).answer, "READ: a.py\n");

    // The markers spelled out, in an answer about the format, are words.
    CHECK_EQ(parsed(answers({"A", " message", " starts", " <|", "start", "|>", "user", "<|", "end", "|>"})),
             kAnswers + "A message starts <|start|>user<|end|>");

    // Cut off inside a header, it has said nothing more.
    CHECK_EQ(parsed(then(thinks({"Look", "."}), {kChannel, "fin"})), kThinks + "Look." + kNext);
    CHECK_EQ(parsed({kChannel, "commentary", " to", "=", "functions", ".read"}), "");
}

TEST(what_follows_a_broken_harmony_header_is_thinking) {
    // The one that was shown as a reply. "to=??commentary?" is a recipient
    // and nothing else a header has comes after it.
    CHECK_EQ(parsed(kLost), kThinks + "Let's check the page");
    CHECK_EQ(filtered(kLost).answer, "");
    CHECK_EQ(filtered(kLost).reasoning, "Let's check the page");

    // After it has thought, which is where the rest used to be lost. Its
    // thinking is a paragraph each.
    const Tokens later = then(thinks({"Look", "."}), kLost);
    CHECK_EQ(parsed(later), kThinks + "Look." + kNext + kThinks + "\n\nLet's check the page");
    CHECK_EQ(filtered(later).answer, "");
    CHECK_EQ(filtered(later).reasoning, "Look.\n\nLet's check the page");

    // And the answer after it is the answer.
    const Tokens answered = then(kLost, answers({"No", "."}));
    CHECK_EQ(parsed(answered), kThinks + "Let's check the page" + kNext + kAnswers + "No.");
    CHECK_EQ(filtered(answered).answer, "No.");
    CHECK_EQ(filtered(answered).reasoning, "Let's check the page");

    // Broken elsewhere: after the channel's name, in it, a channel there is
    // not, a recipient that never ends, and no header at all once it has
    // shown it writes them.
    CHECK_EQ(parsed({kChannel, "commentary", " to", "=", "??", " We", " should", " look"}), kThinks + "We should look");
    CHECK_EQ(parsed({kChannel, "analysis", " We", " should", " look"}), kThinks + "We should look");
    CHECK_EQ(parsed({kChannel, "We", " should", " look"}), kThinks + "We should look");
    CHECK_EQ(parsed({kChannel, "analyst", kMessage, "Look", "."}), kThinks + "Look.");
    CHECK_EQ(parsed({" to", "=", std::string(300, 'x'), "Look", "."}), kThinks + "Look.");
    CHECK_EQ(filtered(then(thinks({"Look", "."}), {" We", " need", " a", " page"})).answer, "");
    // One that is over before its message began, with and without words in it.
    CHECK_EQ(parsed(then({kChannel, "commentary", " Hm", "."}, answers({"No", "."}))), kThinks + "Hm." + kNext + kAnswers + "No.");
    CHECK_EQ(parsed(then({kChannel, "analysis"}, answers({"No", "."}))), kThinks + kNext + kAnswers + "No.");
}

TEST(a_harmony_answer_with_its_header_only_half_there_is_still_the_answer) {
    // On the final channel, with no <|message|> after it.
    CHECK_EQ(parsed({kChannel, "final", " No", ",", " there", " is", " not", "."}), kAnswers + "No, there is not.");
    // What the final channel is written in changes nothing about it.
    CHECK_EQ(parsed({kChannel, "final", " ", kConstrain, "json", kMessage, "{}"}), kAnswers + "{}");
    CHECK_EQ(filtered({kChannel, "final", " ", kConstrain, "json", kMessage, "{}"}).answer, "{}");
    // A message and no channel is an answer, and so are bare words at the
    // start of a reply: that is what a fine-tune using half of the format, or
    // none, means by them.
    CHECK_EQ(parsed({kMessage, "No", "."}), kAnswers + "No.");
    CHECK_EQ(parsed({" No", ",", " to", " be", " sure"}), kAnswers + "No, to be sure");
    CHECK_EQ(filtered({" to", " be", " sure"}).answer, "to be sure");
    CHECK_EQ(filtered({" to"}).answer, "to");
    // A line of Crucible's own where the channel's name goes, as gpt-oss puts
    // one, is what the round is for.
    CHECK_EQ(parsed({kChannel, "LIST", ":", " ."}), kAnswers + "LIST: .");
    CHECK_EQ(filtered({kChannel, "NOTE", ":", " no", " tests"}).answer, "NOTE: no tests");
    // The marks between two messages left out.
    CHECK_EQ(parsed({kChannel, "analysis", kMessage, "Look", ".", kStart, "assistant", kChannel, "final", kMessage, "No"}),
             kThinks + "Look." + kNext + kAnswers + "No");
    CHECK_EQ(parsed({kChannel, "analysis", kMessage, "Look", ".", kEnd, kChannel, "final", kMessage, "No"}),
             kThinks + "Look." + kNext + kAnswers + "No");
    CHECK_EQ(parsed({kChannel, "analysis", kMessage, "Look", ".", kChannel, "final", kMessage, "No"}),
             kThinks + "Look." + kNext + kAnswers + "No");
    // The role in pieces, as another vocabulary may have it.
    CHECK_EQ(parsed({kChannel, "analysis", kMessage, "Look", ".", kEnd, kStart, "assist", "ant", kChannel, "final", kMessage, "No"}),
             kThinks + "Look." + kNext + kAnswers + "No");
}

TEST(a_harmony_call_is_read_whatever_is_wrong_with_its_header) {
    const std::string called = kCalls + "{\"path\": \"a.py\"}";
    // Without the namespace, with the channel twice, with somebody else named
    // as well, on the wrong channel, and before the channel as after it.
    CHECK_EQ(parsed(with_path({kChannel, "commentary", " to", "=", "read_file", " json"})), called);
    CHECK_EQ(parsed(with_path({" to", "=", "functions", ".read_file", kChannel, "commentary", kChannel, "commentary"})), called);
    CHECK_EQ(parsed(with_path({" to", "=", "??", kChannel, "commentary", " to", "=", "functions", ".read_file"})), called);
    CHECK_EQ(parsed(with_path({kChannel, "analysis", " to", "=", "functions", ".read_file", " code"})), called);
    CHECK_EQ(parsed(with_path({" to", "=", "functions", ".read_file", kChannel, "commentary"})), called);
    CHECK_EQ(filtered(with_path({" to", "=", "functions", ".read_file", kChannel, "commentary"})).answer, "READ: a.py\n");
    CHECK_EQ(parsed(then(kLost, with_path({kChannel, "commentary", " to", "=", "functions", ".read_file"}))),
             kThinks + "Let's check the page" + kNext + called);

    // To a function nobody offered: thinking, for a client, and the line that
    // means the same for the loop, which reads those.
    const Tokens habit{kChannel,  "commentary", " to", "=", "container", ".exec", " code", kMessage, "{\"cmd\":[\"bash\",",
                       "\"-lc\",\"ls -R\"]}"};
    CHECK_EQ(parsed(habit), kThinks + "{\"cmd\":[\"bash\",\"-lc\",\"ls -R\"]}");
    CHECK_EQ(parsed(habit, /*lines=*/true), kAnswers + "RUN: ls -R");
    CHECK_EQ(filtered(habit).answer, "RUN: ls -R\n");
    // One no line means is it working something out, for both.
    const Tokens python{kChannel, "analysis", " to", "=", "python", " code", kMessage, "print(1)"};
    CHECK_EQ(parsed(python, /*lines=*/true), kThinks + "print(1)");
    CHECK_EQ(filtered(python).reasoning, "print(1)");
    // To the assistant is to nobody.
    CHECK_EQ(parsed({kChannel, "commentary", " to", "=", "assistant", kChannel, "analysis", kMessage, "Look"}), kThinks + "Look");
}

TEST(a_harmony_reply_is_over_when_somebody_else_speaks) {
    // It asks itself the next question, or makes up what a tool said.
    for (const Tokens& next : {Tokens{"user", kMessage, "And", " then", "?"},
                               Tokens{"functions", ".read_file", " to", "=", "assistant", kMessage, "x"}}) {
        Tokens reply = answers({"No", "."});
        reply.insert(reply.end(), {kEnd, kStart});
        reply.insert(reply.end(), next.begin(), next.end());
        CHECK_EQ(filtered(reply).answer, "No.");
        CHECK_EQ(parsed(reply), kAnswers + "No." + kEnd);
    }
    // The parser reads nothing after the answer, so there is no use in more.
    HarmonyReader reader;
    reader.parser = true;
    HarmonyMessages messages(reader);
    for (const std::string& token : answers({"No", "."})) {
        messages.feed(token);
        CHECK(!messages.over());
    }
    messages.feed(kEnd);
    CHECK(messages.over());
    CHECK_EQ(messages.feed(kStart) + messages.flush(), "");
}

TEST(gpt_oss_thinking_aloud_after_a_broken_header_is_not_its_reply) {
    if (!can_load()) {
        return;
    }
    // Written by a model rather than handed over: through its template with a
    // tool offered and without one, the plain way, and in the Bench's batch.
    const auto every_way = [](const Tokens& reply, const std::string& thinking, const std::string& answer) {
        for (const bool offered : {true, false}) {
            const auto got = got_from(reply, [offered](const Scripted& s) { return asked_through_its_template(s, offered); });
            if (!got) {
                return;
            }
            CHECK_EQ(got->thinking, thinking);
            CHECK_EQ(got->answer, answer);
            CHECK(got->calls.empty());
        }
        for (const bool batch : {true, false}) {
            const auto got = got_from(reply, [batch](const Scripted& s) { return asked_plainly(s, batch); });
            if (got) {
                CHECK_EQ(got->thinking, thinking);
                CHECK_EQ(got->answer, answer);
            }
        }
    };
    every_way(kLost, "Let's check the page", "");
    every_way(then(thinks({"Look", "."}), kLost), "Look.\n\nLet's check the page", "");
    every_way(then(kLost, answers({"No", "."})), "Let's check the page", "No.");
    every_way(then(thinks({"Look", "."}), answers({"No", "."})), "Look.", "No.");

    // The call after one is made.
    const auto called = got_from(
        then(kLost, with_path({kChannel, "commentary", " to", "=", "functions", ".read_file", " ", kConstrain, "json"})),
        [](const Scripted& s) { return asked_through_its_template(s, true); });
    if (called) {
        CHECK_EQ(called->thinking, "Let's check the page");
        CHECK_EQ(called->answer, "");
        CHECK_EQ(called->calls.size(), std::size_t{1});
        if (!called->calls.empty()) {
            CHECK_EQ(called->calls.front().name, "read_file");
            CHECK_EQ(called->calls.front().arguments, "{\"path\": \"a.py\"}");
        }
    }
    // And one to a function it was never offered is a line for the loop,
    // which reads those, and nothing a client is shown.
    for (const bool lines : {true, false}) {
        const auto habit = got_from(then(thinks({"Look", "."}), {kChannel, "commentary", " to", "=", "container", ".exec", " code",
                                                                 kMessage, "{\"cmd\":\"ls", " -R\"}"}),
                                    [lines](const Scripted& s) { return asked_through_its_template(s, true, lines); });
        if (habit) {
            CHECK_EQ(habit->answer, std::string(lines ? "RUN: ls -R" : ""));
            CHECK(habit->calls.empty());
        }
    }
}
