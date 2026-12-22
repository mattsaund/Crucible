// SPDX-License-Identifier: MIT
//
// Editing the transcript: stopping a turn, deleting one, and re-asking one.
//
// These are index operations on a vector, which is exactly why they are worth
// pinning. A delete that removes the wrong entry, or an off-by-one in the
// truncate that a re-ask does, produces a transcript that still looks
// plausible -- the questions are all real questions and the answers are all
// real answers, they have simply stopped belonging to each other. Nothing about
// that is visible until somebody reads back through it.
//
// The other half of each of these operations is putting the engine's own
// conversation history back in step, which lives in the desktop app. What is
// checkable here is the rule it follows: only exchanges that actually produced
// an answer are worth handing back to an expert.
#include "test_helpers.hpp"

#include "crucible/engine/state.hpp"

namespace {

using crucible::AppState;
using crucible::Snapshot;
using crucible::Turn;

/// Three finished turns, numbered so a misplaced one is obvious.
///
/// Filled in place rather than returned: AppState owns the mutex the engine
/// and the renderer meet across, so it is neither copyable nor movable.
void three_turns(AppState& state) {
    for (int i = 1; i <= 3; ++i) {
        Turn turn;
        turn.prompt = "question " + std::to_string(i);
        turn.reply  = "answer " + std::to_string(i);
        state.restore_turn(turn);
    }
}

std::vector<std::string> prompts_of(const AppState& state) {
    std::vector<std::string> out;
    for (const Turn& turn : state.snapshot().turns) {
        out.push_back(turn.prompt);
    }
    return out;
}

/// The rule App::rebuild_history follows, so the reason for it can be checked
/// without a window: an expert is told about exchanges that happened, and a
/// turn that failed or was stopped did not happen.
std::size_t history_pairs(const AppState& state) {
    std::size_t pairs = 0;
    for (const Turn& turn : state.snapshot().turns) {
        if (!turn.failed && !turn.canceled && !turn.reply.empty()) {
            ++pairs;
        }
    }
    return pairs;
}

}  // namespace

// ---------------------------------------------------------------------------

TEST(deleting_a_turn_takes_the_one_that_was_asked_for) {
    AppState state;
    three_turns(state);
    state.remove_turn(1);

    const std::vector<std::string> left = prompts_of(state);
    CHECK_EQ(left.size(), std::size_t{2});
    // The one before it and the one after it, still in order and still
    // themselves. A delete that shuffled these would leave a transcript that
    // reads perfectly and says something nobody wrote.
    CHECK_EQ(left[0], std::string("question 1"));
    CHECK_EQ(left[1], std::string("question 3"));
}

TEST(deleting_past_the_end_does_nothing_rather_than_something_worse) {
    // The transcript is edited from a frame that was drawn against a snapshot,
    // and a reply can finish between the two. An index that has gone stale must
    // land on nothing at all.
    AppState state;
    three_turns(state);
    state.remove_turn(3);
    state.remove_turn(99);
    CHECK_EQ(prompts_of(state).size(), std::size_t{3});
}

TEST(re_asking_drops_the_turns_that_answered_a_different_conversation) {
    // Asking question 2 again means question 2 and everything after it goes.
    // The replies that followed were answers in a conversation that is now
    // going to be a different one; leaving them would show an expert's replies
    // to a context it never saw.
    AppState state;
    three_turns(state);
    state.truncate_turns(1);

    const std::vector<std::string> left = prompts_of(state);
    CHECK_EQ(left.size(), std::size_t{1});
    CHECK_EQ(left[0], std::string("question 1"));
}

TEST(re_asking_the_last_turn_leaves_the_ones_before_it) {
    AppState state;
    three_turns(state);
    state.truncate_turns(2);
    CHECK_EQ(prompts_of(state).size(), std::size_t{2});

    // And truncating at the end is a no-op, not an empty transcript.
    state.truncate_turns(2);
    CHECK_EQ(prompts_of(state).size(), std::size_t{2});
    state.truncate_turns(99);
    CHECK_EQ(prompts_of(state).size(), std::size_t{2});
}

TEST(a_stopped_turn_is_not_a_failed_one) {
    AppState state;
    three_turns(state);
    state.cancel_turn(1);

    const Snapshot snapshot = state.snapshot();
    CHECK(snapshot.turns[1].canceled);
    // Stopping is not an error and must not be dressed as one: "could not
    // load, turn off GPU-only compute" is bad advice to give somebody who
    // pressed stop.
    CHECK(!snapshot.turns[1].failed);
    CHECK(!snapshot.turns[1].streaming);
    // And it leaves what had already arrived alone. A reply cut off halfway is
    // still half an answer, and throwing it away on the way out is a second
    // loss on top of the one the user asked for.
    CHECK_EQ(snapshot.turns[1].reply, std::string("answer 2"));
}

TEST(only_exchanges_that_happened_go_back_to_the_expert) {
    AppState state;
    three_turns(state);
    CHECK_EQ(history_pairs(state), std::size_t{3});

    // A stopped turn drops out of the context. Left in, it teaches the model
    // that trailing off mid-answer is a thing that happens in this
    // conversation -- and models are obliging about that sort of hint.
    state.cancel_turn(0);
    CHECK_EQ(history_pairs(state), std::size_t{2});

    state.fail_turn(1, "the card ran out of memory");
    CHECK_EQ(history_pairs(state), std::size_t{1});

    // Deleting the last good one leaves nothing to tell the expert about.
    state.remove_turn(2);
    CHECK_EQ(history_pairs(state), std::size_t{0});
}

TEST(a_turn_keeps_what_it_waited_for_its_models_however_it_ended) {
    AppState state;
    three_turns(state);
    state.finish_turn(0, GenerationStats{}, 1200);
    state.fail_turn(1, "the card ran out of memory", 2300);
    state.cancel_turn(2, 3400);
    const Snapshot now = state.snapshot();
    CHECK_EQ(now.turns[0].load_ms, 1200L);
    CHECK_EQ(now.turns[1].load_ms, 2300L);
    CHECK_EQ(now.turns[2].load_ms, 3400L);
}

// ---------------------------------------------------------------------------
// Frames share turns, and a turn a frame holds never changes under it
// ---------------------------------------------------------------------------

TEST(a_frame_shares_the_turns_that_did_not_change_and_keeps_its_own_copy_of_the_one_that_did) {
    AppState state;
    three_turns(state);
    const std::size_t live = state.begin_turn("question 4");
    state.append_reply(live, "ans");

    const Snapshot first = state.snapshot();
    state.append_reply(live, "wer 4");
    const Snapshot second = state.snapshot();

    // The finished turns are the same turns, not copies of them.
    for (std::size_t i = 0; i < 3; ++i) {
        CHECK(first.turns.shared(i) == second.turns.shared(i));
        CHECK_EQ(first.turns[i].revision, second.turns[i].revision);
    }
    // The one being written was copied before the write, so the frame taken
    // before it still reads what it read then, and the new one says so.
    CHECK_EQ(first.turns[3].reply, std::string("ans"));
    CHECK_EQ(second.turns[3].reply, std::string("answer 4"));
    CHECK(first.turns[3].revision < second.turns[3].revision);
    // Every revision is its own.
    CHECK(first.turns[0].revision != first.turns[1].revision);
}

TEST(what_a_turn_is_doing_keeps_its_time_and_the_last_of_what_it_prints) {
    crucible::AppState state;
    crucible::Activity running;
    running.kind   = "run";
    running.label  = "Running";
    running.detail = "make";
    running.since  = 1000;
    state.set_activity(running);
    // The same thing said again goes on counting from when it began.
    crucible::Activity again = running;
    again.since = 0;
    state.set_activity(again);
    const crucible::Snapshot same = state.snapshot();
    CHECK(same.activity.has_value() && same.activity->since == 1000);
    // Output is counted, and only the last of it kept.
    for (int line = 0; line < 2000; ++line) {
        state.activity_output("compiling unit " + std::to_string(line) + "\n");
    }
    const crucible::Activity seen = *state.snapshot().activity;
    CHECK_EQ(seen.lines, std::uint32_t{2000});
    CHECK(seen.tail.size() <= 4096);
    CHECK(seen.tail.find("compiling unit 1999\n") != std::string::npos);
    CHECK(seen.tail.find("compiling unit 0\n") == std::string::npos);
    // Something else starts its own time, and a turn that is over takes it away.
    crucible::Activity other;
    other.kind  = "read";
    other.label = "Reading the prompt";
    state.set_activity(other);
    CHECK(state.snapshot().activity->since != 1000);
    state.set_busy(true);
    state.set_busy(false);
    CHECK(!state.snapshot().activity.has_value());
}

TEST(a_long_file_being_written_keeps_its_last_lines_whole_and_so_does_a_long_line_printed) {
    // A megabyte of a page written through a call, handed over whole as it
    // grows, with a broken byte at its start and a character cut in two at
    // its end, as a stream that has not finished one leaves it. What is kept
    // is its last lines, from the start of one, and whole UTF-8.
    crucible::AppState state;
    crucible::Activity writing;
    writing.kind   = "write";
    writing.label  = "Writing";
    writing.detail = "page.html";
    std::string text = "\xFF";
    for (int line = 0; text.size() < (std::size_t{1} << 20); ++line) {
        text += "<p>line " + std::to_string(line) + " caf\xC3\xA9</p>\n";
    }
    const std::string last = text.substr(text.rfind("<p>line "));
    text += "\xC3";
    writing.tail = text;
    state.set_activity(writing);
    const std::string tail = state.snapshot().activity->tail;
    CHECK(tail.size() <= crucible::Activity::kTail);
    CHECK(tail.rfind("<p>line ", 0) == 0);
    CHECK(tail.find(last) != std::string::npos);
    CHECK(tail.size() >= 3 && tail.compare(tail.size() - 3, 3, "\xEF\xBF\xBD") == 0);
    CHECK(crucible::detail::is_utf8(tail));

    // A command's output too. A line longer than what is kept is the whole
    // of it, not the end of what came before run into the end of it.
    crucible::Activity running;
    running.kind   = "run";
    running.label  = "Running";
    running.detail = "make";
    state.set_activity(running);
    state.activity_output("first");
    std::string lines;
    for (int line = 0; line < 1000; ++line) {
        lines += "line " + std::to_string(1000 + line) + "\n";
    }
    state.activity_output(lines);
    const crucible::Activity ran = *state.snapshot().activity;
    CHECK(ran.tail.size() <= crucible::Activity::kTail);
    CHECK(ran.tail.find("first") == std::string::npos);
    CHECK(ran.tail.rfind("line ", 0) == 0);
    CHECK(ran.tail.find("line 1999\n") != std::string::npos);
    CHECK_EQ(ran.lines, std::uint32_t{1000});
}
