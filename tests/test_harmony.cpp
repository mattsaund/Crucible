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
    bool                  cut    = false;   ///< it ran to the longest a reply may be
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
    got.calls  = result.calls;
    got.prompt = result.stats.prompt_tokens;
    got.cut    = result.stats.hit_limit;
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
    got.prompt = result.stats.prompt_tokens;
    got.cut    = result.stats.hit_limit;
    return got;
}

/// `reply` from a model that says exactly it, asked by `ask`. The markers come
/// more than once in one, so each token is told from its place, and the place
/// from how long the prompt is, which the first of the two is asked for.
template <typename Ask>
std::optional<Got> got_from(const Tokens& reply, const Ask& ask, const std::map<std::size_t, std::string>& instead = {}) {
    ScriptedModel script;
    script.says          = reply;
    script.instead       = instead;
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
            CHECK(!got.cut);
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
    // One that is a marker, where there is nothing for it to mark, is not.
    CHECK_EQ(parsed(answers({kMessage, "No", kConstrain, "."})), kAnswers + "No.");

    // Cut off inside a header, it has said nothing more.
    CHECK_EQ(parsed(then(thinks({"Look", "."}), {kChannel, "fin"})), kThinks + "Look." + kNext);
    CHECK_EQ(parsed({kChannel, "commentary", " to", "=", "functions", ".read"}), "");
}

TEST(what_harmony_says_on_the_way_to_its_answer_is_no_part_of_it) {
    // "Let's test? Just trust. Provide final answer." stood at the top of the
    // answer, for commentary is what is said to the person before a call.
    const std::string aside = "<|channel|>commentary<|message|>";
    const Tokens      done{kChannel, "commentary", kMessage, "Done", "."};
    const Tokens      page = answers({"Here", " is", " the", " page", "."});
    CHECK_EQ(parsed(then(done, page)), kThinks + "Done." + kNext + kAnswers + "Here is the page.");
    CHECK_EQ(filtered(then(done, page)).answer, "Here is the page.");
    CHECK_EQ(filtered(then(done, thinks({"Now", " say", " so", "."}))).reasoning, "Done.\n\nNow say so.");
    // The header left out between the two, and marks where nothing was said.
    Tokens run_on = done;
    run_on.insert(run_on.end(), page.begin(), page.end());
    CHECK_EQ(parsed(run_on), kThinks + "Done." + kNext + kAnswers + "Here is the page.");
    CHECK_EQ(parsed(then({kChannel, "commentary", kMessage}, page)), kThinks + kNext + kAnswers + "Here is the page.");

    // An answer that says less than it did leaves both, a paragraph each: it
    // was "It adds up now.Done."
    const Tokens fixed{kChannel, "commentary", kMessage, "It", " adds", " up", " now", "."};
    CHECK_EQ(parsed(then(fixed, answers({"Done", "."}))), aside + "It adds up now." + kNext + kAnswers + "\n\nDone.");
    CHECK_EQ(parsed(then(then(fixed, answers({"Done", "."})), answers({"More"}))),
             aside + "It adds up now." + kNext + kAnswers + "\n\nDone." + kEnd);
    CHECK_EQ(parsed(then(fixed, answers({}))), aside + "It adds up now." + kNext + kAnswers + "\n\n");
    // All it said, and what it said before more thinking or another of them.
    CHECK_EQ(parsed(done), aside + "Done.");
    CHECK_EQ(parsed(then(done, {kChannel, "fin"})), aside + "Done." + kNext);
    CHECK_EQ(parsed(then(done, thinks({"Now", " say", " so", "."}))), aside + "Done." + kNext + kThinks + "Now say so.");
    CHECK_EQ(parsed(then(fixed, done)), aside + "It adds up now." + kNext + aside + "\n\nDone.");

    // It comes in one piece with the call it was said before, and before a
    // line for the loop, but one that goes on is handed on as it comes.
    HarmonyReader reader;
    reader.parser    = true;
    reader.lines     = true;
    reader.functions = {"read_file"};
    HarmonyMessages messages(reader);
    for (const std::string& token : then(done, {kChannel, "commentary", " to", "=", "functions", ".read_file"})) {
        CHECK_EQ(messages.feed(token), "");
    }
    CHECK_EQ(messages.feed(kMessage), aside + "Done." + kNext + kCalls);
    CHECK_EQ(parsed(then(done, {kChannel, "commentary", " to", "=", "container", ".exec", kMessage, "{\"cmd\":\"ls\"}"}), true),
             aside + "Done." + kNext + kAnswers + "\n\nRUN: ls");
    HarmonyMessages long_one(reader);
    std::string     handed;
    for (const std::string& token : Tokens{kChannel, "commentary", kMessage}) {
        handed += long_one.feed(token);
    }
    CHECK_EQ(handed, "");
    for (int i = 0; i < 100; ++i) {
        handed += long_one.feed(" more ");
    }
    CHECK_EQ(handed.size(), aside.size() + 600);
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

TEST(a_harmony_reply_is_held_to_the_forms_gpt_oss_writes) {
    // What a message is written in, as llama.cpp's grammar has it: a blank
    // before the marker, and then a word of any length.
    const std::string typed = "([ ]+ <[200003]>? [A-Za-z0-9_-]+)?";
    const std::string rules =
        "analysis ::= <[200005]> \"analysis\" <[200008]> message-content end\n"
        "end ::= <[200007]>\n"
        "final ::= <[200005]> \"final\" " + typed + " <[200008]> message-content\n"
        "message-content ::= until-9\n"
        "root ::= (start analysis)* (tool-0 | start final)\n"
        "start ::= <[200006]> \"assistant\"\n"
        "tool-0 ::= (\"read_file\" " + typed + " <[200008]>) \"{\" [A-Za-z0-9_-]+ \"}\"\n"
        "until-9 ::= | !<[200007]> until-9\n";
    const std::string held  = harmony_grammar(rules);
    const std::string known = "((\" \"? <[200003]> | \" \") (\"json\" | \"code\"))?";
    CHECK_EQ(held.find("[ ]+"), std::string::npos);
    CHECK(held.find("\"final\" " + known + " <[200008]> message-content end?\n") != std::string::npos);
    CHECK(held.find("(\"read_file\" " + known + " <[200008]>) \"{\" [A-Za-z0-9_-]+ \"}\"") != std::string::npos);
    // The same where the vocabulary has no token for the marker.
    std::string spelled = rules;
    for (std::size_t at = 0; (at = spelled.find("<[200003]>", at)) != std::string::npos;) {
        spelled.replace(at, 10, "\"<|constrain|>\"");
    }
    CHECK_EQ(harmony_grammar(spelled).find("[ ]+"), std::string::npos);
    // With no function to call, no call.
    std::string answers_only = rules;
    answers_only.replace(answers_only.find("(tool-0 | start final)"), 22, "start (final | unsolicited)");
    CHECK(harmony_grammar(answers_only).find("root ::= (start analysis)* start final\n") != std::string::npos);
    // Some other format's grammar is not one to change, or to use.
    CHECK_EQ(harmony_grammar("root ::= \"{\" [ ]+ \"}\"\n"), "");
    CHECK_EQ(harmony_grammar(""), "");
}

/// A reply it has no better sense than to want, through its template, and
/// what it says where that is refused.
std::optional<Got> held_to_it(const Tokens& reply, const std::map<std::size_t, std::string>& instead, bool offered = true) {
    return got_from(reply, [offered](const Scripted& s) { return asked_through_its_template(s, offered); }, instead);
}

MODEL_TEST(gpt_oss_cannot_write_a_header_it_would_be_lost_in) {
    // The slip that a build ended on: "<|constrain|>write_file-please-read-1",
    // and 4,900 tokens more of it.
    const auto slipped = held_to_it({kChannel, "commentary", " to", "=", "functions", ".read_file", kConstrain, "write", "_file",
                                     "-please", "-read", "-1"},
                                    {{7, "json"}, {8, kMessage}, {9, kPath[0]}, {10, kPath[1]}, {11, "<|call|>"}});
    // A recipient that is none, and a function that is not there, which
    // gpt-oss calls out of habit.
    const auto lost  = held_to_it(kLost, {{2, "functions"}, {3, ".read_file"}, {4, kChannel}, {5, "commentary"}, {6, " code"},
                                          {7, kMessage}, {8, "{\"path\": \"a.py\"}"}});
    const auto habit = held_to_it({kChannel, "commentary", " to", "=", "container", ".exec", " code", kMessage, "{\"cmd\":", "\"ls\"}"},
                                  {{4, "functions"}, {5, ".read_file"}, {8, kPath[0]}});
    for (const auto& got : {slipped, lost, habit}) {
        if (!got) {
            continue;
        }
        CHECK_EQ(got->thinking + got->answer, "");
        CHECK_EQ(got->calls.size(), std::size_t{1});
        if (!got->calls.empty()) {
            CHECK_EQ(got->calls.front().name, "read_file");
            CHECK(json::parse(got->calls.front().arguments).contains("path"));
        }
    }
    // Over before it answered, and a call where there is nothing to call.
    const auto cut = held_to_it({kChannel, "analysis", kMessage, "Look", ".", "<|return|>", "x", "x", "x", "x", "x", "x"},
                                {{5, kEnd}, {6, kStart}, {7, "assistant"}, {8, kChannel}, {9, "final"}, {10, kMessage}});
    if (cut) {
        CHECK_EQ(cut->thinking, "Look.");
        CHECK_EQ(cut->answer, "x");
    }
    const auto alone = held_to_it({kChannel, "commentary", " to", "=", "functions", ".read_file", kConstrain, "json", kMessage, "{}"},
                                  {{4, "assistant"}, {5, kChannel}, {6, "final"}, {7, kMessage}}, /*offered=*/false);
    if (alone) {
        CHECK_EQ(alone->answer, "{}");
        CHECK(alone->calls.empty());
    }
}

MODEL_TEST(gpt_oss_thinking_aloud_after_a_broken_header_is_not_its_reply) {
    // Written by a model rather than handed over, where nothing holds it to
    // the format: the plain way, and in the Bench's batch.
    const auto plainly = [](const Tokens& reply, const std::string& thinking, const std::string& answer) {
        for (const bool batch : {true, false}) {
            const auto got = got_from(reply, [batch](const Scripted& s) { return asked_plainly(s, batch); });
            if (got) {
                CHECK_EQ(got->thinking, thinking);
                CHECK_EQ(got->answer, answer);
            }
        }
    };
    plainly(kLost, "Let's check the page", "");
    plainly(then(thinks({"Look", "."}), kLost), "Look.\n\nLet's check the page", "");
    plainly(then(kLost, answers({"No", "."})), "Let's check the page", "No.");

    // And a good reply, every way there is.
    const Tokens good = then(thinks({"Look", "."}), answers({"No", "."}));
    const Tokens said = then({kChannel, "commentary", kMessage, "Done", "."}, answers({"Look", " here", "."}));
    plainly(good, "Look.", "No.");
    plainly(said, "Done.", "Look here.");
    for (const bool offered : {true, false}) {
        const auto ask = [offered](const Scripted& s) { return asked_through_its_template(s, offered); };
        if (const auto got = got_from(good, ask)) {
            CHECK_EQ(got->thinking, "Look.");
            CHECK_EQ(got->answer, "No.");
            CHECK(got->calls.empty());
        }
        if (const auto got = got_from(said, ask)) {
            CHECK_EQ(got->thinking, "Done.");
            CHECK_EQ(got->answer, "Look here.");
        }
    }
}
