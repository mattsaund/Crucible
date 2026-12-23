// SPDX-License-Identifier: MIT
//
// A session: separating reasoning from the answer, streaming it a byte at a
// time, counting the tokens it cost, and writing the history to disk.
#include "test_helpers.hpp"

#include <chrono>
#include <fstream>

#include "crucible/app/relocate.hpp"
#include "crucible/llm/loaded_model.hpp"
#include "crucible/llm/model_host.hpp"
#include "crucible/util/format.hpp"
#include "crucible/util/platform.hpp"

// ---------------------------------------------------------------------------
// Reasoning and answer
// ---------------------------------------------------------------------------

namespace {

/// Feed `text` through a filter one `chunk` bytes at a time, so a test can ask
/// what happens when a marker is split across the boundary -- which is the
/// ordinary case, since a marker is several tokens long.
ResponseFilter::Piece filter_in_chunks(std::string_view text, std::size_t chunk) {
    ResponseFilter filter;
    ResponseFilter::Piece total;
    for (std::size_t at = 0; at < text.size(); at += chunk) {
        const ResponseFilter::Piece piece = filter.feed(text.substr(at, chunk));
        total.reasoning += piece.reasoning;
        total.answer    += piece.answer;
    }
    const ResponseFilter::Piece last = filter.flush();
    total.reasoning += last.reasoning;
    total.answer    += last.answer;
    return total;
}

}  // namespace

TEST(a_model_that_marks_nothing_is_left_alone) {
    // The common case, and the one that must not regress: a model with no
    // reasoning convention at all produces exactly what it produced before.
    const std::string plain = "Water boils at 100 C at sea level.";
    for (const std::size_t chunk : {1U, 3U, 7U, 999U}) {
        const ResponseFilter::Piece out = filter_in_chunks(plain, chunk);
        CHECK_EQ(out.answer, plain);
        CHECK(out.reasoning.empty());
    }
}

TEST(harmony_channels_are_split_into_working_and_answer) {
    // What gpt-oss actually emits. llama.cpp classifies these markers as
    // user-defined rather than control, so they arrive as visible text and the
    // whole analysis channel lands in the transcript unless something sorts it.
    const std::string raw =
        "<|channel|>analysis<|message|>We need the boiling point. It is 100 C."
        "<|end|><|start|>assistant<|channel|>final<|message|>"
        "Water boils at 100 °C at sea level.";

    for (const std::size_t chunk : {1U, 2U, 5U, 11U, 999U}) {
        const ResponseFilter::Piece out = filter_in_chunks(raw, chunk);
        CHECK_EQ(out.answer, "Water boils at 100 °C at sea level.");
        CHECK_EQ(out.reasoning, "We need the boiling point. It is 100 C.");
    }
}

TEST(the_role_between_harmony_messages_is_not_part_of_either) {
    // "assistant" appears between <|end|> and <|channel|>. It is a header, and
    // putting it at the front of the answer is exactly the kind of stray text
    // that makes a reply look broken.
    const ResponseFilter::Piece out = filter_in_chunks(
        "<|channel|>analysis<|message|>x<|end|><|start|>assistant"
        "<|channel|>final<|message|>y", 1);
    CHECK_EQ(out.answer, "y");
    CHECK_EQ(out.reasoning, "x");
}

TEST(think_tags_are_split_the_same_way) {
    // DeepSeek-R1, Qwen3 and most of what followed them.
    for (const std::size_t chunk : {1U, 4U, 999U}) {
        const ResponseFilter::Piece out =
            filter_in_chunks("<think>Let me work this out.</think>The answer is 42.", chunk);
        CHECK_EQ(out.answer, "The answer is 42.");
        CHECK_EQ(out.reasoning, "Let me work this out.");
    }
}

TEST(gemma_fours_thinking_is_split_off_and_its_empty_pair_is_gone) {
    // Gemma 4 thinks between <|channel>thought and <channel|>, and opens a
    // reply it did not think for with the pair and nothing in it.
    for (const std::size_t chunk : {1U, 3U, 999U}) {
        const ResponseFilter::Piece thought =
            filter_in_chunks("<|channel>thought\nWork it out.<channel|>The answer is 42.", chunk);
        CHECK_EQ(thought.answer, "The answer is 42.");
        CHECK_EQ(thought.reasoning, "\nWork it out.");
        const ResponseFilter::Piece none = filter_in_chunks("<|channel>thought<channel|>Paris.", chunk);
        CHECK_EQ(none.answer, "Paris.");
        CHECK(none.reasoning.empty());
    }
}

TEST(a_less_than_sign_in_an_answer_is_still_a_less_than_sign) {
    // The filter holds text back when it might be the start of a marker, and
    // the risk is that it holds back something that never was one -- or worse,
    // silently eats it.
    const std::string code = "if (a < b) { x<y; } // <not a marker> <|nope|>";
    for (const std::size_t chunk : {1U, 3U, 999U}) {
        CHECK_EQ(filter_in_chunks(code, chunk).answer, code);
    }
}

TEST(a_reply_cut_off_mid_marker_does_not_lose_its_last_characters) {
    // Hitting the token limit part way through "<|chan" leaves bytes held back
    // that nothing else will ever resolve. flush() is what releases them.
    ResponseFilter filter;
    ResponseFilter::Piece out = filter.feed("done <|chan");
    CHECK_EQ(out.answer, "done ");
    out = filter.flush();
    CHECK_EQ(out.answer, "<|chan");
}

TEST(the_filter_knows_when_the_answer_has_started) {
    // What the status line reads to say "thinking" rather than "answering".
    ResponseFilter filter;
    CHECK(filter.answering());  // a model with no markers is answering at once
    filter.feed("<|channel|>analysis<|message|>working");
    CHECK(!filter.answering());
    filter.feed("<|end|><|start|>assistant<|channel|>final<|message|>hello");
    CHECK(filter.answering());
}

// ---------------------------------------------------------------------------
// UTF-8 streaming
// ---------------------------------------------------------------------------

// --- a model's own tool calls ---------------------------------------------
//
// Each of these is a round gpt-oss actually produced in a cook, copied out of
// a trace. Before the filter knew about them every one of them arrived as an
// empty answer, and the journal said "(said nothing)" three hundred times.

TEST(a_protocol_line_written_where_a_channel_name_goes_is_the_answer) {
    // No <|message|> at all: the model put its message after <|channel|>.
    const std::string raw =
        "<|channel|>NOTE: The project has no test file. Need to list.<|end|>"
        "<|start|>assistant<|channel|>LIST: .";
    for (const std::size_t chunk : {1U, 5U, 999U}) {
        const ResponseFilter::Piece out = filter_in_chunks(raw, chunk);
        CHECK(out.answer.find("NOTE: The project has no test file. Need to list.\n") != std::string::npos);
        CHECK(out.answer.find("\nLIST: .") != std::string::npos);
        // The LIST is the call: the note says it is about to list, and an
        // action after a note is what a model that narrates means to do.
        const std::optional<tools::ToolCall> call = tools::parse_tool_call(out.answer, out.reasoning);
        CHECK(call.has_value());
        if (call) {
            CHECK(call->kind == tools::ToolKind::List);
        }
    }
}

TEST(a_shell_call_in_the_models_own_format_becomes_run) {
    const std::string raw =
        "<|channel|>analysis<|message|>Let us look around.<|end|>"
        "<|start|>assistant<|channel|>commentary to=container.exec code<|message|>"
        "{\"cmd\":[\"bash\",\"-lc\",\"ls -R\"]}";
    for (const std::size_t chunk : {1U, 7U, 999U}) {
        const ResponseFilter::Piece out = filter_in_chunks(raw, chunk);
        CHECK_EQ(out.answer, std::string("RUN: ls -R\n"));
        CHECK_EQ(out.reasoning, std::string("Let us look around."));
    }
}

TEST(a_call_addressed_to_a_verb_carries_the_verb) {
    const ResponseFilter::Piece out = filter_in_chunks(
        "<|channel|>commentary to=LIST <|constrain|>1<|message|>LIST: .\n", 3);
    CHECK_EQ(out.answer, std::string("LIST: .\n"));
}

TEST(a_recipient_in_the_role_header_counts_too) {
    const ResponseFilter::Piece out = filter_in_chunks(
        "<|start|>assistant to=functions.read<|channel|>commentary json<|message|>"
        "{\"path\": \"orbit.py\"}<|call|>", 4);
    CHECK_EQ(out.answer, std::string("READ: orbit.py\n"));
}

TEST(a_write_in_the_models_own_format_keeps_the_whole_file) {
    const ResponseFilter::Piece out = filter_in_chunks(
        "<|channel|>commentary to=functions.write_file <|constrain|>json<|message|>"
        "{\"path\": \"a.py\", \"content\": \"x = 1\\ny = 2\"}<|call|>", 6);
    const std::optional<tools::ToolCall> call = tools::parse_tool_call(out.answer, out.reasoning);
    CHECK(call.has_value());
    if (call) {
        CHECK(call->kind == tools::ToolKind::Write);
        CHECK_EQ(call->argument, std::string("a.py"));
        CHECK_EQ(call->content, std::string("x = 1\ny = 2"));
    }
}

TEST(a_call_to_a_tool_crucible_does_not_have_stays_reasoning) {
    const ResponseFilter::Piece out = filter_in_chunks(
        "<|channel|>analysis to=python code<|message|>print(1)<|call|>", 2);
    CHECK(out.answer.empty());
    CHECK_EQ(out.reasoning, std::string("print(1)"));
}

TEST(an_ordinary_channel_name_with_no_message_is_not_an_answer) {
    // A real channel cut off before its message is not a message.
    const ResponseFilter::Piece out = filter_in_chunks("<|channel|>analysis", 1);
    CHECK(out.answer.empty());
    // And a final answer is untouched by any of the above.
    const ResponseFilter::Piece plain = filter_in_chunks(
        "<|channel|>final<|message|>The answer is 2x.", 3);
    CHECK_EQ(plain.answer, std::string("The answer is 2x."));
}

TEST(each_call_is_read_the_way_its_tool_reads_arguments) {
    CHECK_EQ(harmony_call_line("container.exec", R"({"cmd":["python3","-m","pytest","-q"]})"),
             std::string("RUN: python3 -m pytest -q"));
    CHECK_EQ(harmony_call_line("functions.run", R"({"command": "make"})"), std::string("RUN: make"));
    CHECK_EQ(harmony_call_line("functions.list_dir", "{}"), std::string("LIST: ."));
    CHECK_EQ(harmony_call_line("functions.search", R"({"query": "orbital speed"})"),
             std::string("SEARCH: orbital speed"));
    CHECK_EQ(harmony_call_line("functions.done", R"({"summary": "added docstrings"})"),
             std::string("DONE: added docstrings"));
    CHECK_EQ(harmony_call_line("READ", "orbit.py"), std::string("READ: orbit.py"));
    CHECK(harmony_call_line("browser.open", R"({"id": 3})").empty());
    // A file that itself holds a fence is written with the other delimiter.
    CHECK(harmony_call_line("write", R"({"path": "R.md", "content": "```\ncode\n```"})")
              .find("<<<") != std::string::npos);
    // An edit is an EDIT: what was there and what goes instead. As a WRITE,
    // the changed lines alone replaced the whole file.
    CHECK_EQ(harmony_call_line("functions.edit_file",
                               R"({"path": "a.py", "old_str": "x = 1", "new_str": "x = 2"})"),
             std::string("EDIT: a.py\n<<<<<<< SEARCH\nx = 1\n=======\nx = 2\n>>>>>>> REPLACE"));
    CHECK(harmony_call_line("functions.edit_file", R"({"path": "a.py", "text": "x = 2"})").empty());
    // A body already in the protocol passes through, EDIT included.
    CHECK_EQ(harmony_call_line("functions.run", "EDIT: a.py"), std::string("EDIT: a.py"));
}

TEST(utf8_lengths_are_read_from_the_lead_byte) {
    CHECK_EQ(detail::utf8_length('a'),  1);
    CHECK_EQ(detail::utf8_length(0xC3), 2);
    CHECK_EQ(detail::utf8_length(0xE2), 3);
    CHECK_EQ(detail::utf8_length(0xF0), 4);
    CHECK_EQ(detail::utf8_length(0x80), 1);  // stray continuation: make progress
}

TEST(a_reply_going_in_circles_is_told_from_one_going_somewhere) {
    // The shape gpt-oss fell into on the benchmarks: the same few lines over.
    std::string looping = "We need to count the words. ";
    for (int i = 0; i < 40; ++i) {
        looping += "Let's check again: the answer must have three paragraphs and no commas. ";
    }
    CHECK(detail::ends_in_loop(looping));
    // A short period is caught as surely as a long one.
    CHECK(detail::ends_in_loop(std::string(2000, '\n')));
    // Varied text of any length is not, and neither is a thing said twice:
    // "repeat the request word for word" is an instruction, not a loop.
    std::string going;
    for (int i = 0; i < 400; ++i) {
        going += "Step " + std::to_string(i) + ": add " + std::to_string(i * 7) + " to the total.\n";
    }
    CHECK(!detail::ends_in_loop(going));
    std::string twice = "Write a poem about the sea in exactly four lines, without commas. ";
    twice += twice;
    CHECK(!detail::ends_in_loop(twice + going));
    // Only the end is read: a loop at the end of a long reply counts, and
    // one the reply has left behind does not.
    CHECK(detail::ends_in_loop(going + looping));
    CHECK(!detail::ends_in_loop(looping + going));
}

TEST(complete_utf8_passes_straight_through) {
    std::string buffer = "hello";
    CHECK_EQ(detail::take_complete_utf8(buffer), std::string("hello"));
    CHECK(buffer.empty());

    buffer = "caf\xC3\xA9";  // café
    CHECK_EQ(detail::take_complete_utf8(buffer), std::string("caf\xC3\xA9"));
    CHECK(buffer.empty());
}

TEST(split_codepoints_are_held_back_until_complete) {
    // The exact failure this guards against: a token ending mid-codepoint would
    // otherwise be printed as a replacement character.
    std::string buffer = "abc\xE2\x80";           // '…' missing its last byte
    CHECK_EQ(detail::take_complete_utf8(buffer), std::string("abc"));
    CHECK_EQ(buffer, std::string("\xE2\x80"));

    buffer += "\xA6";                              // the byte finally arrives
    CHECK_EQ(detail::take_complete_utf8(buffer), std::string("\xE2\x80\xA6"));
    CHECK(buffer.empty());
}

TEST(a_four_byte_emoji_arriving_one_byte_at_a_time) {
    const std::string emoji = "\xF0\x9F\xA6\x87";  // 🦇, which Crucible has earned
    std::string buffer;
    std::string emitted;
    for (const char byte : emoji) {
        buffer += byte;
        emitted += detail::take_complete_utf8(buffer);
    }
    CHECK_EQ(emitted, emoji);
    CHECK(buffer.empty());
}

TEST(empty_buffer_is_handled) {
    std::string buffer;
    CHECK_EQ(detail::take_complete_utf8(buffer), std::string());
    CHECK(buffer.empty());
}

// ---------------------------------------------------------------------------
// Token accounting
// ---------------------------------------------------------------------------

TEST(usage_accumulates_across_turns) {
    GenerationStats first;
    first.prompt_tokens = 100;
    first.output_tokens = 50;
    first.output_ms     = 1000.0;

    GenerationStats second;
    second.prompt_tokens = 200;
    second.output_tokens = 150;
    second.output_ms     = 3000.0;

    TokenUsage usage;
    usage.add(first);
    usage.add(second);

    CHECK_EQ(usage.input_tokens, std::uint64_t{300});
    CHECK_EQ(usage.output_tokens, std::uint64_t{200});
    CHECK_EQ(usage.turns, std::uint64_t{2});
    CHECK_EQ(usage.total_tokens(), std::uint64_t{500});
    // 200 output tokens in 4 seconds.
    CHECK(std::abs(usage.tokens_per_second() - 50.0) < 0.001);
}

TEST(a_rate_is_only_reported_once_there_is_something_to_divide) {
    TokenUsage empty;
    CHECK(std::abs(empty.tokens_per_second()) < 0.001);

    TokenUsage no_time;
    no_time.output_tokens = 100;
    CHECK(std::abs(no_time.tokens_per_second()) < 0.001);
}

TEST(a_conversation_put_on_screen_carries_none_of_the_last_ones_context) {
    // The line under the box is the conversation's own: what it read, what
    // it wrote and how full its context is. All three start again with a new
    // one, or one reopened, and the third is measured by its next turn.
    AppState state;
    TokenUsage spent;
    spent.input_tokens  = 4000;
    spent.output_tokens = 300;
    state.set_session_usage(spent);
    state.set_context_used(5200, 131072);

    state.set_session_usage({});
    const Snapshot fresh = state.snapshot();
    CHECK_EQ(fresh.session_usage.input_tokens, std::uint64_t{0});
    CHECK_EQ(fresh.context_used, 0);
    CHECK_EQ(fresh.context_size, 0);

    state.set_context_used(900, 131072);
    CHECK_EQ(state.snapshot().context_used, 900);
    CHECK_EQ(state.snapshot().context_size, 131072);
}

// ---------------------------------------------------------------------------
// Session history
// ---------------------------------------------------------------------------

namespace {

Turn finished_turn(std::string prompt, std::string reply, int output_tokens) {
    Turn turn;
    turn.prompt        = std::move(prompt);
    turn.reply         = std::move(reply);
    turn.output_tokens = output_tokens;
    turn.streaming     = false;
    return turn;
}

}  // namespace

TEST(a_session_round_trips_through_disk) {
    TempDir temp;
    const ScopedDataHome scoped(temp.path());

    SessionStore store(Project::current());
    std::vector<Turn> turns{
        finished_turn("what is a tensor?", "A tensor is...", 42),
        finished_turn("and a manifold?", "A manifold is...", 58),
    };
    turns[1].route = RouteDecision{"mathematics", 0.9F, RouteSource::Model, "picked"};

    TokenUsage usage;
    usage.input_tokens  = 30;
    usage.output_tokens = 100;
    usage.turns         = 2;

    std::string error;
    CHECK(store.save(turns, usage, error));
    CHECK(error.empty());

    std::vector<Turn> loaded;
    TokenUsage loaded_usage;
    CHECK(store.load(store.session_id(), loaded, loaded_usage, error));
    CHECK_EQ(loaded.size(), std::size_t{2});
    CHECK_EQ(loaded[0].prompt, std::string("what is a tensor?"));
    CHECK_EQ(loaded[1].reply, std::string("A manifold is..."));
    CHECK_EQ(loaded[1].output_tokens, 58);
    CHECK(loaded[1].route.has_value());
    CHECK_EQ(loaded[1].route->expert, ExpertId("mathematics"));
    // How it was routed has to survive too: labeling a resumed turn
    // "fallback" when the delegator chose it is an untrue claim about history.
    CHECK_EQ(static_cast<int>(loaded[1].route->source), static_cast<int>(RouteSource::Model));
    CHECK(std::abs(loaded[1].route->confidence - 0.9F) < 0.001F);
    CHECK_EQ(loaded_usage.output_tokens, std::uint64_t{100});
}

TEST(a_turns_thinking_is_kept_so_a_reopened_conversation_can_show_it) {
    TempDir temp;
    const ScopedDataHome scoped(temp.path());
    SessionStore store(Project::current());
    std::vector<Turn> turns{finished_turn("is 391 prime?", "No: 17 x 23.", 20),
                            finished_turn("and 2?", "Yes.", 2)};
    turns[0].reasoning = "Try 17: 17 * 23 = 391.";
    std::string error;
    CHECK(store.save(turns, TokenUsage{}, error));

    std::vector<Turn> loaded;
    TokenUsage usage;
    CHECK(store.load(store.session_id(), loaded, usage, error));
    CHECK_EQ(loaded.size(), std::size_t{2});
    CHECK_EQ(loaded[0].reasoning, std::string("Try 17: 17 * 23 = 391."));
    CHECK_EQ(loaded[0].reply, std::string("No: 17 x 23."));
    CHECK(loaded[1].reasoning.empty());
    // A turn with none writes nothing for it.
    std::ifstream in(store.project().dir / "sessions" / (store.session_id() + ".json"));
    const nlohmann::json saved = nlohmann::json::parse(in);
    CHECK(saved["turns"][0].contains("reasoning"));
    CHECK(!saved["turns"][1].contains("reasoning"));
}

TEST(a_reopened_answer_still_says_how_much_went_in) {
    TempDir temp;
    const ScopedDataHome scoped(temp.path());
    SessionStore store(Project::current());
    std::vector<Turn> turns{finished_turn("summarize this file", "It reads a config.", 41)};
    turns[0].prompt_tokens = 779;
    std::string error;
    CHECK(store.save(turns, TokenUsage{}, error));

    std::vector<Turn> loaded;
    TokenUsage usage;
    CHECK(store.load(store.session_id(), loaded, usage, error));
    CHECK_EQ(loaded.size(), std::size_t{1});
    if (!loaded.empty()) {
        CHECK_EQ(loaded[0].prompt_tokens, 779);   // the "779 in" under the reply
        CHECK_EQ(loaded[0].output_tokens, 41);
    }

    // A chat saved before the count was kept opens with none, not a failure.
    const std::filesystem::path file = store.project().dir / "sessions" / (store.session_id() + ".json");
    nlohmann::json saved;
    {
        std::ifstream in(file);
        saved = nlohmann::json::parse(in);
    }
    CHECK_EQ(saved["turns"][0].value("prompt_tokens", 0), 779);
    saved["turns"][0].erase("prompt_tokens");
    std::ofstream(file) << saved.dump();
    loaded.clear();
    CHECK(store.load(store.session_id(), loaded, usage, error));
    CHECK_EQ(loaded.size(), std::size_t{1});
    if (!loaded.empty()) {
        CHECK_EQ(loaded[0].prompt_tokens, 0);
        CHECK_EQ(loaded[0].reply, std::string("It reads a config."));
    }
}

TEST(a_conversation_opened_again_shows_what_each_turn_did) {
    TempDir temp;
    const ScopedDataHome scoped(temp.path());
    SessionStore store(Project::current());

    Turn turn = finished_turn("make a page", "Made it.", 0);
    turn.actions.push_back(TurnAction{"read app.js", "", "", ""});
    turn.actions.push_back(TurnAction{"created index.html  +3", "+<h1>Hi</h1>\n", "index.html", ""});
    turn.actions.push_back(TurnAction{"Writing takes over: the README", "", "", ""});
    turn.actions.push_back(TurnAction{"rendered index.html to page.png", "", "", "/tmp/page.png"});
    // A body too long to keep keeps its line.
    turn.actions.push_back(TurnAction{"ran the tests", std::string(200 * 1024, 'x'), "", ""});
    std::string error;
    CHECK(store.save({turn}, TokenUsage{}, error));

    std::vector<Turn> loaded;
    TokenUsage        usage;
    CHECK(store.load(store.session_id(), loaded, usage, error));
    CHECK_EQ(loaded.size(), std::size_t{1});
    if (!loaded.empty()) {
        CHECK_EQ(loaded[0].actions.size(), std::size_t{5});
    }
    if (!loaded.empty() && loaded[0].actions.size() == 5) {
        CHECK_EQ(loaded[0].actions[0].summary, std::string("read app.js"));
        CHECK_EQ(loaded[0].actions[1].body, std::string("+<h1>Hi</h1>\n"));
        CHECK_EQ(loaded[0].actions[1].language, std::string("index.html"));
        CHECK_EQ(loaded[0].actions[2].summary, std::string("Writing takes over: the README"));
        CHECK_EQ(loaded[0].actions[3].picture, std::string("/tmp/page.png"));
        CHECK_EQ(loaded[0].actions[4].summary, std::string("ran the tests"));
        CHECK(loaded[0].actions[4].body.empty());
    }
}

TEST(a_conversation_from_when_a_message_could_become_a_build_opens_as_what_it_left) {
    TempDir temp;
    const ScopedDataHome scoped(temp.path());

    SessionStore store(Project::current());
    std::vector<Turn> turns{finished_turn("make me a todo app", "Made index.html and app.js.", 0),
                            finished_turn("now add dark mode", "Done: a toggle in the header.", 0)};
    std::string error;
    CHECK(store.save(turns, TokenUsage{}, error));

    // The first as a build wrote it: its journal's id beside what it left.
    const std::filesystem::path file = store.project().dir / "sessions" / (store.session_id() + ".json");
    nlohmann::json saved;
    {
        std::ifstream in(file);
        saved = nlohmann::json::parse(in);
    }
    saved["turns"][0]["build"] = "20261026-210000";
    std::ofstream(file, std::ios::trunc) << saved.dump();

    // Nothing reads the id: the turn opens as its prompt and what the build
    // left, which is what the turns after it were about.
    std::vector<Turn> loaded;
    TokenUsage loaded_usage;
    CHECK(store.load(store.session_id(), loaded, loaded_usage, error));
    CHECK_EQ(loaded.size(), std::size_t{2});
    if (loaded.size() == 2) {
        CHECK_EQ(loaded[0].prompt, std::string("make me a todo app"));
        CHECK_EQ(loaded[0].reply, std::string("Made index.html and app.js."));
        CHECK_EQ(loaded[1].reply, std::string("Done: a toggle in the header."));
    }
    // And the next save leaves it out.
    CHECK(store.save(loaded, TokenUsage{}, error));
    std::ifstream in(file);
    const nlohmann::json again = nlohmann::json::parse(in);
    CHECK(!again["turns"][0].contains("build"));
}

TEST(every_route_source_survives_a_round_trip_through_its_name) {
    for (const RouteSource source : {RouteSource::Model, RouteSource::Keyword,
                                     RouteSource::Forced, RouteSource::Fallback}) {
        CHECK_EQ(static_cast<int>(route_source_from_name(route_source_name(source))),
                 static_cast<int>(source));
    }
    CHECK_EQ(static_cast<int>(route_source_from_name("something else")),
             static_cast<int>(RouteSource::Fallback));
}

TEST(a_prompt_still_running_is_kept_as_one_that_was_cut_off) {
    TempDir temp;
    const ScopedDataHome scoped(temp.path());

    SessionStore store(Project::current());
    std::vector<Turn> turns{finished_turn("done", "an answer", 10)};
    Turn in_flight;
    in_flight.prompt    = "build me a site";
    in_flight.reply     = "half an ans";
    in_flight.streaming = true;
    in_flight.actions.push_back({"wrote index.html  +40", "", "", ""});
    in_flight.actions.push_back({"ran npm install", "", "", ""});
    turns.push_back(in_flight);

    std::string error;
    CHECK(store.save(turns, TokenUsage{}, error));

    // Crucible went away there: what it had done is not lost with it.
    std::vector<Turn> loaded;
    TokenUsage usage;
    CHECK(store.load(store.session_id(), loaded, usage, error));
    CHECK_EQ(loaded.size(), std::size_t{2});
    CHECK(!loaded[0].interrupted);
    CHECK(loaded[1].interrupted);
    CHECK(loaded[1].canceled);
    CHECK(!loaded[1].streaming);
    CHECK_EQ(loaded[1].prompt, std::string("build me a site"));
    CHECK_EQ(loaded[1].reply, std::string("half an ans"));
    CHECK_EQ(loaded[1].actions.size(), std::size_t{2});

    // The expert is told what was asked and done, and what it had said.
    TurnList list;
    for (const Turn& turn : loaded) {
        list.push_back(turn);
    }
    const std::vector<ChatMessage> history = history_of(list);
    CHECK_EQ(history.size(), std::size_t{4});
    CHECK_EQ(history[2].content, std::string("build me a site"));
    CHECK_EQ(history[3].content, std::string("(Cut off before it was finished. Done by then:"
                                             "\n- wrote index.html  +40\n- ran npm install)\n\nhalf an ans"));

    // Saved again with more after it, it is still what it was.
    loaded.push_back(finished_turn("go on", "finished it", 4));
    CHECK(store.save(loaded, TokenUsage{}, error));
    CHECK(store.load(store.session_id(), loaded, usage, error));
    CHECK_EQ(loaded.size(), std::size_t{3});
    CHECK(loaded[1].interrupted);

    // And one that goes on to finish is written over as what it came to.
    turns[1].streaming = false;
    turns[1].reply     = "the whole answer";
    CHECK(store.save(turns, TokenUsage{}, error));
    CHECK(store.load(store.session_id(), loaded, usage, error));
    CHECK_EQ(loaded.size(), std::size_t{2});
    CHECK(!loaded[1].interrupted);
    CHECK(!loaded[1].canceled);
    CHECK_EQ(loaded[1].reply, std::string("the whole answer"));
}

TEST(an_expert_is_told_what_it_had_said_when_it_was_cut_off) {
    const auto told = [](const std::string& reply, bool acted = false) {
        Turn turn;
        turn.prompt      = "a long story about the sea";
        turn.reply       = reply;
        turn.canceled    = true;
        turn.interrupted = true;
        if (acted) {
            turn.actions.push_back({"wrote sea.md  +9", "", "", ""});
        }
        TurnList list;
        list.push_back(turn);
        const std::vector<ChatMessage> history = history_of(list);
        CHECK_EQ(history.size(), std::size_t{2});
        CHECK_EQ(history[0].content, turn.prompt);
        return history[1].content;
    };
    const std::string cut = "(Cut off before it was finished.)\n\n";
    CHECK_EQ(told("The sea was wide.\n\nIt was also deep, and"), cut + "The sea was wide.\n\nIt was also deep, and");
    CHECK_EQ(told(""), std::string("(Cut off before it was answered.)"));
    CHECK_EQ(told("", true), std::string("(Cut off before it was finished. Done by then:\n- wrote sea.md  +9)"));
    // A call it was still writing was never made, and is not told as if it had been.
    CHECK_EQ(told("I will start with the page.\n\nWRITE: index.html\n```html\n<!DOCTYPE html>\n<html>"),
             cut + "I will start with the page.");
    CHECK_EQ(told("WRITE: index.html\n```html\n<!DOCTYPE html>", true),
             std::string("(Cut off before it was finished. Done by then:\n- wrote sea.md  +9)"));
}

TEST(what_a_turn_did_is_kept_however_it_ended) {
    TempDir temp;
    const ScopedDataHome scoped(temp.path());
    SessionStore store(Project::current());

    // Stopped before it said a word, after it had written a file.
    Turn stopped;
    stopped.prompt   = "write a page";
    stopped.canceled = true;
    stopped.actions.push_back({"wrote page.html  +12", "", "", ""});
    // Failed the same way.
    Turn failed;
    failed.prompt = "and another";
    failed.failed = true;
    failed.reply  = "the model could not be loaded";
    failed.actions.push_back({"wrote other.html  +3", "", "", ""});
    // Failed having done nothing: its reply is the error, and no history.
    Turn nothing;
    nothing.prompt = "hello";
    nothing.failed = true;
    nothing.reply  = "no expert is configured";

    std::string error;
    CHECK(store.save({stopped, failed, nothing}, TokenUsage{}, error));
    std::vector<Turn> loaded;
    TokenUsage usage;
    CHECK(store.load(store.session_id(), loaded, usage, error));
    CHECK_EQ(loaded.size(), std::size_t{2});
    CHECK(loaded[0].canceled);
    CHECK(!loaded[0].interrupted);
    CHECK(loaded[1].failed);
    CHECK_EQ(loaded[1].actions.size(), std::size_t{1});
    // Neither is an answer, so neither is given back to an expert.
    TurnList list;
    for (const Turn& turn : loaded) {
        list.push_back(turn);
    }
    CHECK(history_of(list).empty());
}

TEST(sessions_are_listed_newest_first_with_the_first_prompt_as_the_title) {
    TempDir temp;
    const ScopedDataHome scoped(temp.path());

    SessionStore store(Project::current());
    std::string error;

    store.adopt("20260101-120000");
    CHECK(store.save({finished_turn("the older question", "...", 5)}, TokenUsage{}, error));

    store.adopt("20260830-090000");
    CHECK(store.save({finished_turn("the newer question", "...", 5)}, TokenUsage{}, error));

    const std::vector<SessionSummary> listed = store.list();
    CHECK_EQ(listed.size(), std::size_t{2});
    CHECK_EQ(listed[0].id, std::string("20260830-090000"));
    CHECK_EQ(listed[0].title, std::string("the newer question"));
    CHECK_EQ(listed[1].title, std::string("the older question"));
    CHECK_EQ(listed[0].turns, 1);
}

TEST(a_conversation_named_once_keeps_its_name_and_is_listed_by_it) {
    TempDir temp;
    const ScopedDataHome scoped(temp.path());
    SessionStore store(Project::current());
    std::string error;

    store.adopt("20261005-090000");
    store.set_name("Math homework");
    CHECK(store.save({finished_turn("can you check problem 3", "...", 5)}, TokenUsage{}, error));
    // A later save keeps it, and so does picking the conversation up again.
    CHECK(store.save({finished_turn("can you check problem 3", "...", 5),
                      finished_turn("and problem 4", "...", 5)}, TokenUsage{}, error));
    store.begin_new_session();
    CHECK(store.name().empty());
    store.adopt("20261005-090000");
    CHECK_EQ(store.name(), std::string("Math homework"));

    // One that was put away before its name came back is named in its file.
    store.adopt("20261005-100000");
    CHECK(store.save({finished_turn("plan a trip", "...", 5)}, TokenUsage{}, error));
    CHECK(store.rename("20261005-100000", "Trip to Lisbon", error));

    const std::vector<SessionSummary> listed = store.list();
    CHECK_EQ(listed.size(), std::size_t{2});
    CHECK_EQ(listed[0].name, std::string("Trip to Lisbon"));
    CHECK_EQ(listed[1].name, std::string("Math homework"));
    CHECK_EQ(listed[1].title, std::string("can you check problem 3"));
}

TEST(recent_chats_come_from_every_project_newest_first) {
    TempDir temp;
    const ScopedDataHome scoped(temp.path() / "data");
    std::filesystem::create_directories(temp.path() / "alpha");
    std::filesystem::create_directories(temp.path() / "beta");
    std::filesystem::create_directories(temp.path() / "gone");
    std::string error;
    {
        SessionStore alpha(Project::at(temp.path() / "alpha"));
        alpha.adopt("20261001-080000");
        CHECK(alpha.save({finished_turn("alpha old", "...", 1)}, TokenUsage{}, error));
        alpha.adopt("20261003-080000");
        alpha.set_name("Alpha new");
        CHECK(alpha.save({finished_turn("alpha new", "...", 1)}, TokenUsage{}, error));
        SessionStore beta(Project::at(temp.path() / "beta"));
        beta.adopt("20261002-080000");
        CHECK(beta.save({finished_turn("beta", "...", 1)}, TokenUsage{}, error));
        SessionStore gone(Project::at(temp.path() / "gone"));
        gone.adopt("20261004-080000");
        CHECK(gone.save({finished_turn("gone", "...", 1)}, TokenUsage{}, error));
    }
    // A folder that is no longer there could not be opened again.
    std::filesystem::remove_all(temp.path() / "gone");

    const std::vector<SessionSummary> chats = recent_chats(10);
    CHECK_EQ(chats.size(), std::size_t{3});
    if (chats.size() == 3) {
        CHECK_EQ(chats[0].name, std::string("Alpha new"));
        CHECK_EQ(chats[1].title, std::string("beta"));
        CHECK_EQ(chats[2].title, std::string("alpha old"));
        CHECK(chats[1].project == Project::at(temp.path() / "beta").root);
    }
    CHECK_EQ(recent_chats(1).size(), std::size_t{1});
}

TEST(a_chats_scratch_folder_is_told_apart_from_a_project) {
    TempDir temp;
    const char* home = std::getenv("HOME");
    const std::string previous = home != nullptr ? home : "";
    set_env("HOME", temp.path().string());
    CHECK(is_scratch(temp.path() / ".crucible" / "Scratchpad" / "20261005-120000"));
    CHECK(is_scratch(temp.path() / ".crucible" / "Scratchpad"));
    CHECK(!is_scratch(temp.path() / ".crucible" / "Scratchpadding"));
    CHECK(!is_scratch(temp.path() / "Crucible" / "Scratchpad" / "20261005-120000"));
    CHECK(!is_scratch(temp.path() / "code" / "orbit"));
    CHECK(!is_scratch({}));
    set_env("HOME", previous);
}

namespace {

/// HOME, and the folders for data and settings, in a temporary folder for
/// the life of a test, and put back afterwards.
class ScopedHome {
public:
    explicit ScopedHome(const std::filesystem::path& home) {
        for (const char* name : {"HOME", "XDG_DATA_HOME", "XDG_CONFIG_HOME"}) {
            const char* value = std::getenv(name);
            saved_.push_back({name, value != nullptr ? std::optional<std::string>(value) : std::nullopt});
        }
        set_env("HOME", home.string());
        set_env("XDG_DATA_HOME", (home / "data").string());
        set_env("XDG_CONFIG_HOME", (home / "config").string());
    }
    ~ScopedHome() {
        for (const auto& [name, value] : saved_) {
            if (value) {
                set_env(name, *value);
            } else {
                unset_env(name);
            }
        }
    }
    ScopedHome(const ScopedHome&)            = delete;
    ScopedHome& operator=(const ScopedHome&) = delete;

private:
    std::vector<std::pair<const char*, std::optional<std::string>>> saved_;
};

nlohmann::json read_json(const std::filesystem::path& file) {
    std::ifstream in(file);
    return nlohmann::json::parse(in, nullptr, /*allow_exceptions=*/false);
}

void write_text(const std::filesystem::path& file, const std::string& text) {
    std::filesystem::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << text;
}

}  // namespace

TEST(the_old_scratchpad_is_moved_out_of_sight_with_its_chats) {
    TempDir temp;
    const ScopedHome home(temp.path());
    const std::filesystem::path old_pad = paths::old_scratchpad_dir();
    const std::filesystem::path made    = old_pad / "20261001-100000";
    write_text(made / "index.html", "<h1>Budget</h1>");
    write_text(old_pad.parent_path() / ".DS_Store", "finder");

    // A chat in it, recorded as the store records one: the folder by path,
    // under a history folder named for that path, and a picture it took.
    const Project before = Project::at(made);
    nlohmann::json chat = {{"id", "20261001-100000"}, {"name", "a budget"}, {"project", before.root.string()},
                           {"turns", {{{"prompt", "make it"}, {"picture", (before.root / "shot.png").string()},
                                       {"reply", "It is in " + before.root.string() + " now."}}}}};
    write_text(before.dir / "sessions" / "20261001-100000.json", chat.dump(1, '\t'));
    write_text(paths::projects_dir() / "recent.json",
               nlohmann::json::array({before.root.string(), "/somewhere/else"}).dump(2));
    write_text(paths::trust_file(),
               nlohmann::json({{"trusted", {{{"added", 1}, {"path", old_pad.string()}}}}}).dump(2));

    const std::vector<std::string> said = relocate::scratchpad();
    CHECK(!said.empty());
    CHECK(!said.empty() && said[0].find("out of sight") != std::string::npos);

    // The folder, hidden, and nothing left where it was -- the Finder's
    // litter included.
    const std::filesystem::path now = paths::scratchpad_dir() / "20261001-100000";
    CHECK(std::filesystem::exists(now / "index.html"));
    CHECK(!std::filesystem::exists(old_pad.parent_path()));

    // Its history, under the name its new path gives it, saying where it is.
    const Project after = Project::at(now);
    CHECK(!std::filesystem::exists(before.dir));
    const nlohmann::json moved = read_json(after.dir / "sessions" / "20261001-100000.json");
    CHECK_EQ(moved.value("project", std::string()), after.root.string());
    CHECK_EQ(moved["turns"][0].value("picture", std::string()), (after.root / "shot.png").string());
    // A path in the middle of what somebody said is what they said.
    CHECK_EQ(moved["turns"][0].value("reply", std::string()), "It is in " + before.root.string() + " now.");
    const std::vector<SessionSummary> chats = recent_chats(5);
    CHECK_EQ(chats.size(), std::size_t{1});
    CHECK(!chats.empty() && chats[0].project == after.root);

    // The recent projects and the trust follow it; what is elsewhere stays.
    const nlohmann::json recent = read_json(paths::projects_dir() / "recent.json");
    CHECK_EQ(recent[0].get<std::string>(), after.root.string());
    CHECK_EQ(recent[1].get<std::string>(), std::string("/somewhere/else"));
    const std::string trusted = read_json(paths::trust_file())["trusted"][0].value("path", std::string());
    CHECK(trusted.find(".crucible") != std::string::npos);
    CHECK(trusted.find("Scratchpad") != std::string::npos);

    // And a second start has nothing to do.
    CHECK(relocate::scratchpad().empty());
}

TEST(what_is_not_crucibles_in_the_old_folder_is_left_where_it_is) {
    TempDir temp;
    const ScopedHome home(temp.path());
    const std::filesystem::path old_pad = paths::old_scratchpad_dir();
    write_text(old_pad / "20261001-100000" / "a.txt", "a");
    write_text(old_pad / "20261001-100000" / "same.txt", "newer");
    write_text(old_pad.parent_path() / "notes.txt", "mine");
    // The same folder already in the new Scratchpad: a Crucible from before
    // was still running in it after the first move, and made it again. The
    // two are put back together, the newer of a file both have kept.
    write_text(paths::scratchpad_dir() / "20261001-100000" / "b.txt", "b");
    write_text(paths::scratchpad_dir() / "20261001-100000" / "same.txt", "older");
    const auto past = std::filesystem::file_time_type::clock::now() - std::chrono::hours(1);
    std::filesystem::last_write_time(paths::scratchpad_dir() / "20261001-100000" / "same.txt", past);

    CHECK(!relocate::scratchpad().empty());
    CHECK(std::filesystem::exists(old_pad.parent_path() / "notes.txt"));
    CHECK(!std::filesystem::exists(old_pad));
    const std::filesystem::path merged = paths::scratchpad_dir() / "20261001-100000";
    CHECK(std::filesystem::exists(merged / "a.txt"));
    CHECK(std::filesystem::exists(merged / "b.txt"));
    std::ifstream same(merged / "same.txt");
    std::string kept;
    std::getline(same, kept);
    CHECK_EQ(kept, std::string("newer"));
    CHECK(!std::filesystem::exists(paths::scratchpad_dir() / "20261001-100000-2"));
}

TEST(a_multi_line_prompt_still_makes_a_one_line_title) {
    TempDir temp;
    const ScopedDataHome scoped(temp.path());

    SessionStore store(Project::current());
    std::string error;
    CHECK(store.save({finished_turn("first line\nsecond line", "...", 1)}, TokenUsage{}, error));

    const std::vector<SessionSummary> listed = store.list();
    CHECK_EQ(listed.size(), std::size_t{1});
    // A newline in the title would break the picker's row layout.
    CHECK(listed[0].title.find('\n') == std::string::npos);
    CHECK(listed[0].title.find("second line") != std::string::npos);
}

TEST(the_project_total_counts_each_token_once_however_often_a_session_is_saved) {
    TempDir temp;
    const ScopedDataHome scoped(temp.path());

    SessionStore store(Project::current());
    std::string error;

    TokenUsage usage;
    usage.input_tokens  = 100;
    usage.output_tokens = 200;
    usage.turns         = 1;

    std::vector<Turn> turns{finished_turn("q", "a", 200)};
    CHECK(store.save(turns, usage, error));
    CHECK_EQ(store.project_usage().output_tokens, std::uint64_t{200});

    // Saving the same session again after another turn must add the delta,
    // not the whole total a second time.
    turns.push_back(finished_turn("q2", "a2", 100));
    usage.input_tokens  = 150;
    usage.output_tokens = 300;
    usage.turns         = 2;
    CHECK(store.save(turns, usage, error));

    CHECK_EQ(store.project_usage().output_tokens, std::uint64_t{300});
    CHECK_EQ(store.project_usage().input_tokens, std::uint64_t{150});
    CHECK_EQ(store.project_usage().turns, std::uint64_t{2});
}

TEST(resuming_a_session_does_not_double_count_what_it_already_spent) {
    TempDir temp;
    const ScopedDataHome scoped(temp.path());

    std::string error;
    TokenUsage usage;
    usage.input_tokens  = 100;
    usage.output_tokens = 200;
    usage.turns         = 1;

    std::string id;
    {
        SessionStore store(Project::current());
        CHECK(store.save({finished_turn("q", "a", 200)}, usage, error));
        id = store.session_id();
        CHECK_EQ(store.project_usage().output_tokens, std::uint64_t{200});
    }

    // A second run of Crucible resumes it. Its tokens are already in the total.
    SessionStore resumed(Project::current());
    resumed.adopt(id);
    CHECK(resumed.save({finished_turn("q", "a", 200)}, usage, error));
    CHECK_EQ(resumed.project_usage().output_tokens, std::uint64_t{200});
}

TEST(a_session_can_be_deleted) {
    TempDir temp;
    const ScopedDataHome scoped(temp.path());

    SessionStore store(Project::current());
    std::string error;
    CHECK(store.save({finished_turn("q", "a", 1)}, TokenUsage{}, error));
    CHECK_EQ(store.list().size(), std::size_t{1});

    CHECK(store.remove(store.session_id(), error));
    CHECK_EQ(store.list().size(), std::size_t{0});
    CHECK(!store.remove("20200101-000000", error));
}

TEST(projects_in_different_directories_do_not_share_history) {
    TempDir temp;
    const ScopedDataHome scoped(temp.path());

    // Two directories whose last component is the same -- the case a slug
    // alone would collide on, which is why the key carries a hash.
    TempDir a;
    TempDir b;
    std::filesystem::create_directories(a.path() / "src");
    std::filesystem::create_directories(b.path() / "src");

    const std::filesystem::path original = std::filesystem::current_path();
    std::filesystem::current_path(a.path() / "src");
    const Project first = Project::current();
    std::filesystem::current_path(b.path() / "src");
    const Project second = Project::current();
    std::filesystem::current_path(original);

    CHECK_EQ(first.name, std::string("src"));
    CHECK_EQ(second.name, std::string("src"));
    CHECK(first.dir != second.dir);
}

TEST(system_folders_and_crucibles_own_are_never_projects) {
    TempDir dir;
    ScopedDataHome data(dir.path() / "data");
    // Ordinary folders are.
    std::filesystem::create_directories(dir.path() / "work" / "orbit");
    CHECK(is_project_place(dir.path() / "work" / "orbit"));
    // A filesystem's root is not, nor the home folder itself.
    CHECK(!is_project_place(dir.path().root_path()));
    CHECK(!is_project_place(paths::home_dir()));
    // Nor Crucible's data, nor anything in it.
    CHECK(!is_project_place(paths::data_dir()));
    CHECK(!is_project_place(paths::data_dir() / "projects"));
    // Nor where it is installed: the folder its program is in, and above bin/.
    const std::filesystem::path program = util::executable_path();
    if (!program.empty()) {
        CHECK(!is_project_place(program.parent_path()));
    }
#if defined(_WIN32)
    if (const char* windows = std::getenv("SystemRoot"); windows != nullptr) {
        CHECK(!is_project_place(std::filesystem::path(windows) / "System32"));
        CHECK(!is_project_place(std::filesystem::path(windows) / "SYSTEM32"));
    }
#else
    CHECK(!is_project_place("/usr/lib"));
    CHECK(!is_project_place("/etc"));
#endif
}

TEST(an_old_versions_system32_is_never_remembered_or_listed) {
    TempDir dir;
    ScopedDataHome data(dir.path() / "data");
    std::filesystem::create_directories(dir.path() / "work" / "orbit");
    remember_project(dir.path() / "work" / "orbit");
    // As an older version would have left it: the data folder itself, and a
    // system one, written into the list directly.
    {
        const std::vector<Project> before = recent_projects();
        CHECK_EQ(before.size(), std::size_t{1});
    }
    remember_project(paths::data_dir());
    remember_project(dir.path().root_path());
    std::vector<Project> listed = recent_projects();
    CHECK_EQ(listed.size(), std::size_t{1});
    std::filesystem::create_directories(paths::projects_dir());
    {
        std::ofstream out(paths::projects_dir() / "recent.json");
        out << nlohmann::json(std::vector<std::string>{paths::data_dir().string(),
                                                       (dir.path() / "work" / "orbit").string(),
                                                       dir.path().root_path().string()}).dump();
    }
    listed = recent_projects();
    CHECK_EQ(listed.size(), std::size_t{1});
    if (!listed.empty()) {
        CHECK_EQ(listed.front().name, std::string("orbit"));
    }
}


TEST(a_forgotten_project_leaves_the_list_and_keeps_its_folder) {
    TempDir dir;
    ScopedDataHome data(dir.path() / "data");
    const std::filesystem::path orbit = dir.path() / "work" / "orbit";
    const std::filesystem::path tides = dir.path() / "work" / "tides";
    std::filesystem::create_directories(orbit);
    std::filesystem::create_directories(tides);
    remember_project(orbit);
    remember_project(tides);
    CHECK_EQ(recent_projects().size(), std::size_t{2});

    forget_project(orbit / ".");    // however the path is spelled
    const std::vector<Project> listed = recent_projects();
    CHECK_EQ(listed.size(), std::size_t{1});
    if (!listed.empty()) {
        CHECK_EQ(listed.front().name, std::string("tides"));
    }
    CHECK(std::filesystem::is_directory(orbit));
    remember_project(orbit);        // and opening it again brings it back
    CHECK_EQ(recent_projects().size(), std::size_t{2});
}

TEST(a_deleted_session_is_gone_and_an_id_cannot_reach_outside_its_folder) {
    TempDir temp;
    const ScopedDataHome scoped(temp.path());
    SessionStore store(Project::current());
    std::string error;
    CHECK(store.save({finished_turn("hello", "Hi.", 3)}, TokenUsage{}, error));
    const std::string id = store.session_id();
    CHECK_EQ(store.list().size(), std::size_t{1});

    CHECK(store.remove(id, error));
    CHECK(store.list().empty());
    CHECK(!store.remove(id, error));    // already gone

    std::ofstream(store.project().dir / "keep.json") << "{}";
    CHECK(!store.remove("../keep", error));
    CHECK(std::filesystem::exists(store.project().dir / "keep.json"));
}

TEST(a_turn_holding_bytes_that_are_not_utf8_still_saves) {
    // What a command prints on Windows is in the console's code page, not
    // UTF-8 -- a `dir` listing in many locales carries 0xFF as its thousands
    // separator -- and a Latin-1 file read into a turn is the same on any
    // system. Saving that threw from the window's own thread, which took the
    // window with it: Crucible closed the moment a turn that ran a command
    // was saved.
    TempDir temp;
    const ScopedDataHome scoped(temp.path());
    SessionStore store(Project::current());
    std::vector<Turn> turns{finished_turn("list the folder", "Here it is.", 12)};
    turns[0].actions.push_back({"$ dir -- exit 0", std::string("12\xff" "345 bytes free\n caf\xe9"), ""});
    turns[0].reply += std::string(" \xe2\x82");   // a character cut off at the end of a stream
    std::string error;
    bool saved = false;
    try {
        saved = store.save(turns, TokenUsage{}, error);
    } catch (const std::exception& e) {
        error = std::string("threw: ") + e.what();
    }
    CHECK(saved);
    CHECK_EQ(error, std::string());
}

// ---------------------------------------------------------------------------
// A local model that sees
// ---------------------------------------------------------------------------

namespace {

/// A picture of one color, as a BMP: the simplest file a projector's reader
/// takes, written here rather than kept as a fixture.
std::string solid_bmp(int side, unsigned char r, unsigned char g, unsigned char b) {
    const int row = side * 3;   // a multiple of four for the sides used here
    const int data = row * side;
    std::string out(54, '\0');
    const auto put = [&out](std::size_t at, std::uint32_t value, int bytes) {
        for (int i = 0; i < bytes; ++i) {
            out[at + static_cast<std::size_t>(i)] = static_cast<char>((value >> (8 * i)) & 0xFF);
        }
    };
    out[0] = 'B';
    out[1] = 'M';
    put(2, 54 + static_cast<std::uint32_t>(data), 4);
    put(10, 54, 4);
    put(14, 40, 4);
    put(18, static_cast<std::uint32_t>(side), 4);
    put(22, static_cast<std::uint32_t>(side), 4);
    put(26, 1, 2);
    put(28, 24, 2);
    put(34, static_cast<std::uint32_t>(data), 4);
    for (int i = 0; i < side * side; ++i) {
        out += static_cast<char>(b);
        out += static_cast<char>(g);
        out += static_cast<char>(r);
    }
    return out;
}

}  // namespace

TEST(a_local_model_with_a_projector_reads_a_picture) {
    // Only where a vision model is named: CRUCIBLE_VISION_MODEL, a GGUF with
    // its mmproj projector in the same folder. Too large for every run to
    // fetch, and the one way to know the picture really reaches the model.
    const char* named = std::getenv("CRUCIBLE_VISION_MODEL");
    if (named == nullptr || *named == '\0') {
        return;
    }
    TempDir dir;
    ModelHost host(dir.path() / "llama.log");
    ModelParams params;
    params.model       = named;
    params.path        = named;
    params.n_ctx       = 4096;
    params.max_tokens  = 32;
    params.temperature = 0.0F;
    std::string error;
    LoadedModel* model = host.acquire_expert("eyes", params, {}, {}, error);
    CHECK(model != nullptr);
    if (model == nullptr) {
        std::printf("      %s\n", error.c_str());
        return;
    }
    CHECK(model->sees_images());

    const std::vector<ChatMessage> messages{
        {"user", "What color is this picture? Answer with one word.",
         {ChatImage{"image/bmp", format::base64(solid_bmp(64, 220, 20, 20))}}}};
    const ChatRequest request{messages, params, ""};
    std::string answer;
    ChatSink sink;
    sink.on_text = [&answer](std::string_view text) { answer += text; };
    const ChatResult result = model->chat(request, sink);
    CHECK(result.error.empty());
    std::transform(answer.begin(), answer.end(), answer.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    CHECK(answer.find("red") != std::string::npos);
    if (answer.find("red") == std::string::npos) {
        std::printf("      it said: %s\n", answer.c_str());
    }
}

TEST(a_picture_read_whole_is_read_in_one_micro_batch_or_refused) {
    // The same model at a Batch of 128, below the 256 tokens of a Gemma 3
    // picture, and a picture large enough to take more than that where
    // pictures come in any size. One a model reads with attention both ways
    // is held to 128 tokens and read, or refused with what to raise when its
    // size is fixed. Read in parts it would be misread, and in one batch
    // larger than the micro-batch llama.cpp ends the program. A model that
    // reads pictures one way reads this one too.
    const char* named = std::getenv("CRUCIBLE_VISION_MODEL");
    if (named == nullptr || *named == '\0') {
        return;
    }
    TempDir dir;
    ModelHost host(dir.path() / "llama.log");
    ModelParams params;
    params.model       = named;
    params.path        = named;
    params.n_ctx       = 4096;
    params.n_batch     = 128;
    params.max_tokens  = 32;
    params.temperature = 0.0F;
    std::string error;
    LoadedModel* model = host.acquire_expert("eyes", params, {}, {}, error);
    CHECK(model != nullptr);
    if (model == nullptr) {
        std::printf("      %s\n", error.c_str());
        return;
    }

    const std::vector<ChatMessage> messages{
        {"user", "What color is this picture? Answer with one word.",
         {ChatImage{"image/bmp", format::base64(solid_bmp(1024, 220, 20, 20))}}}};
    std::string answer;
    ChatSink sink;
    sink.on_text = [&answer](std::string_view text) { answer += text; };
    const ChatResult result = model->chat(ChatRequest{messages, params, ""}, sink);
    if (!result.error.empty()) {
        CHECK(result.error.find("Raise \"Batch\" to") != std::string::npos);
        if (result.error.find("Raise \"Batch\" to") == std::string::npos) {
            std::printf("      %s\n", result.error.c_str());
        }
        return;
    }
    std::transform(answer.begin(), answer.end(), answer.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    CHECK(answer.find("red") != std::string::npos);
    if (answer.find("red") == std::string::npos) {
        std::printf("      it said: %s\n", answer.c_str());
    }
}

// ---------------------------------------------------------------------------
// The shelf
// ---------------------------------------------------------------------------

#include "crucible/session/shelf.hpp"

namespace {

void put_text(const std::filesystem::path& file, const std::string& text) {
    std::filesystem::create_directories(file.parent_path());
    std::ofstream(file) << text;
}

}  // namespace

TEST(the_shelf_tells_code_from_things_to_download) {
    using crucible::shelf::is_code;
    using crucible::shelf::kind_of;
    CHECK(is_code("app/index.html"));
    CHECK(is_code("main.rs"));
    CHECK(is_code("Makefile"));
    CHECK(is_code("package.json"));
    CHECK(!is_code("report.pdf"));
    CHECK(!is_code("notes.md"));
    CHECK(!is_code("chart.PNG"));
    CHECK_EQ(kind_of("report.pdf"), std::string("pdf"));
    CHECK_EQ(kind_of("Q3.xlsx"), std::string("sheet"));
    CHECK_EQ(kind_of("chart.PNG"), std::string("image"));
    CHECK_EQ(kind_of("release.zip"), std::string("archive"));
    CHECK_EQ(kind_of("notes.md"), std::string("text"));
    CHECK_EQ(kind_of("thing.xyz"), std::string("file"));
}

TEST(what_a_prompt_made_is_found_on_disk_and_nothing_it_did_not) {
    TempDir dir;
    const std::filesystem::path root = dir.path() / "chat";
    put_text(root / "old.txt", "from before");
    const auto since = std::filesystem::file_time_type::clock::now();
    std::filesystem::last_write_time(root / "old.txt", since - std::chrono::hours(1));
    put_text(root / "index.html", "<p>hi</p>");
    put_text(root / "out" / "report.pdf", "%PDF");          // what a command left
    put_text(root / "target" / "debug" / "main.o.c", "x");  // a build's own code
    put_text(root / "node_modules" / "x" / "logo.png", "x");
    put_text(root / ".git" / "HEAD", "ref");
    const std::vector<std::string> made = crucible::shelf::made_since(root, since - std::chrono::seconds(2));
    CHECK(made == std::vector<std::string>({"index.html", "out/report.pdf"}));
}

TEST(the_shelf_keeps_one_entry_a_file_and_reads_back_what_it_wrote) {
    std::vector<crucible::shelf::Entry> entries;
    CHECK(crucible::shelf::merge(entries, {"a.pdf", "b.html"}, 100));
    CHECK(!crucible::shelf::merge(entries, {"a.pdf"}, 200));
    CHECK_EQ(entries.size(), std::size_t{2});
    CHECK_EQ(entries[0].added, std::int64_t{100});
    const std::vector<crucible::shelf::Entry> back = crucible::shelf::from_json(crucible::shelf::to_json(entries));
    CHECK_EQ(back.size(), std::size_t{2});
    CHECK_EQ(back[1].path, std::string("b.html"));
    CHECK(crucible::shelf::from_json(nlohmann::json("nonsense")).empty());
}

TEST(nothing_on_the_shelf_reaches_outside_its_folder) {
    using crucible::shelf::inside;
    const std::filesystem::path root = "/home/me/chat";
    CHECK_EQ(inside(root, "out/report.pdf"), std::filesystem::path("/home/me/chat/out/report.pdf"));
    CHECK(inside(root, "../other/secret.txt").empty());
    CHECK(inside(root, "/etc/passwd").empty());
    CHECK(inside(root, "").empty());
    CHECK(inside(root, ".").empty());
    CHECK(inside({}, "a.pdf").empty());
}

TEST(a_download_lands_under_a_name_not_taken) {
    // The desktop's own downloads folder, wherever user-dirs.dirs puts it.
    TempDir dir;
    const char* was = std::getenv("XDG_CONFIG_HOME");
    const std::string kept = was != nullptr ? was : "";
    set_env("XDG_CONFIG_HOME", (dir.path() / "config").string());
    put_text(dir.path() / "config" / "user-dirs.dirs",
               "XDG_DOWNLOAD_DIR=\"" + (dir.path() / "Got").string() + "\"\n");
    const std::filesystem::path first = crucible::shelf::download_target("report.pdf");
#if !defined(_WIN32) && !defined(__APPLE__)
    CHECK_EQ(first.parent_path(), dir.path() / "Got");
#endif
    CHECK_EQ(first.filename().string(), std::string("report.pdf"));
    put_text(first, "%PDF");
    CHECK_EQ(crucible::shelf::download_target("report.pdf").filename().string(), std::string("report (2).pdf"));
    std::filesystem::remove(first);
    if (was != nullptr) {
        set_env("XDG_CONFIG_HOME", kept);
    } else {
        unset_env("XDG_CONFIG_HOME");
    }
}
