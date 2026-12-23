// SPDX-License-Identifier: MIT
//
// The Bench's side of the core: how many questions a model is asked at once,
// and the batch that answers them.
#include "test_helpers.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <thread>
#include <utility>

#include <ggml.h>
#include <gguf.h>
#include <llama.h>

#include "crucible/engine/bench_rows.hpp"
#include "crucible/llm/batch_chat.hpp"
#include "crucible/llm/model_host.hpp"
#include "crucible/llm/model_shape.hpp"

namespace {

/// LFM2.5-1.2B's shape, near enough: 6 of 16 layers attend, 8 heads of 64
/// for keys and values in 16 bits, and a small recurrent state for the rest.
ModelShape small_model() {
    ModelShape shape;
    shape.known        = true;
    shape.weights      = 1250ULL << 20;
    shape.kv_per_token = 6 * 2 * 8 * 64 * 2;
    for (int i = 0; i < 16; ++i) {
        shape.units.push_back(ModelUnit{70ULL << 20, 0, i % 3 == 0 ? 0ULL : 16384ULL, false});
    }
    return shape;
}

}  // namespace

TEST(as_many_questions_at_once_as_the_cards_hold_a_cache_for) {
    const ModelShape shape = small_model();
    const std::uint64_t each = shape.kv_bytes(20480) + shape.state_bytes();
    // In steps, so a little memory either way does not change the answers:
    // room for five and a half is four.
    CHECK_EQ(detail::side_by_side(shape, each * 5 + each / 2, 20480, 512, 32), 4);
    CHECK_EQ(detail::side_by_side(shape, each * 7, 20480, 512, 32), 4);
    CHECK_EQ(detail::side_by_side(shape, each * 16, 20480, 512, 32), 16);
    // 27 and 24 at once once gave two runs different answers; both are 24 now.
    CHECK_EQ(detail::side_by_side(shape, each * 27, 20480, 512, 32), 24);
    CHECK_EQ(detail::side_by_side(shape, each * 24, 20480, 512, 32), 24);
    // Never more than the most, and never none.
    CHECK_EQ(detail::side_by_side(shape, each * 100, 20480, 512, 32), 32);
    CHECK_EQ(detail::side_by_side(shape, 0, 20480, 512, 32), 1);
    CHECK_EQ(detail::side_by_side(shape, each * 100, 20480, 512, 1), 1);
    // A smaller context, more of them.
    CHECK(detail::side_by_side(shape, each * 5, 8192, 512, 32) > 5);
}

TEST(a_sliding_window_is_charged_its_window_for_each_question) {
    // gpt-oss's attention: half its layers look 128 back. A question's cache
    // is the whole context on the others and a window on those.
    ModelShape oss;
    oss.known                = true;
    oss.window               = 128;
    oss.kv_per_token         = 24 * 2 * 8 * 64 * 2;
    oss.sliding_kv_per_token = 12 * 2 * 8 * 64 * 2;
    const std::uint64_t each = oss.kv_bytes(20480, oss.sliding_cells(20480, 512, true, 1));
    CHECK(each < oss.kv_bytes(20480) * 6 / 10);
    CHECK_EQ(detail::side_by_side(oss, each * 3, 20480, 512, 32), 2);
}

TEST(a_shape_the_header_did_not_give_is_asked_one_at_a_time) {
    ModelShape unknown;
    CHECK_EQ(detail::side_by_side(unknown, 64ULL << 30, 20480, 512, 32), 1);
    ModelShape no_cache = small_model();
    no_cache.kv_per_token = 0;
    no_cache.units.clear();
    CHECK_EQ(detail::side_by_side(no_cache, 64ULL << 30, 20480, 512, 32), 1);
}

TEST(a_batch_answers_every_question_and_says_when_it_ends) {
    // Only where a model is named: CRUCIBLE_TEST_MODEL, a small GGUF, with a
    // runtime installed that loads it.
    const char* named = std::getenv("CRUCIBLE_TEST_MODEL");
    if (named == nullptr || *named == '\0') {
        return;
    }
    TempDir dir;
    ModelHost host(dir.path() / "llama.log");
    ModelParams params;
    params.model        = named;
    params.path         = named;
    params.n_ctx        = 4 * 2048;
    params.sequences    = 4;
    params.own_caches   = true;
    params.window_cache = true;
    params.temperature  = 0.0F;
    params.max_tokens   = 24;
    std::string  error;
    LoadedModel* model = host.acquire_expert("bench", params, {}, {}, error);
    CHECK(model != nullptr);
    if (model == nullptr) {
        std::printf("      %s\n", error.c_str());
        return;
    }

    // Asked alone first, one question at a time: what each answer should be.
    const std::vector<std::string> questions{"Name a color.", "What is 2 + 3?", "Say hello.",
                                             "Name a planet.", "What is the capital of France?",
                                             "Count to three."};
    std::vector<std::string> alone;
    for (const std::string& question : questions) {
        std::string answer;
        ChatSink    sink;
        sink.on_text = [&answer](std::string_view text) { answer += text; };
        const std::vector<ChatMessage> messages{{"user", question}};
        model->chat(ChatRequest{messages, params, ""}, sink);
        alone.push_back(answer);
    }

    // A batch of one decodes as the model alone does: the same answer.
    {
        BatchChat   one(*model, 1);
        std::string answer;
        ChatSink    sink;
        sink.on_text = [&answer](std::string_view text) { answer += text; };
        CHECK(one.chat({{"user", questions[0]}}, params, sink).error.empty());
        CHECK_EQ(answer, alone[0]);
    }

    std::vector<std::string> together(questions.size());
    std::vector<int>         ended(questions.size(), 0);
    std::vector<ChatResult>  results(questions.size());
    std::mutex               mutex;
    {
        BatchChat batch(*model, 4);
        CHECK_EQ(batch.slots(), 4);
        for (std::size_t i = 0; i < questions.size(); ++i) {
            BatchChat::Ask ask;
            ask.messages     = {{"user", questions[i]}};
            ask.params       = params;
            ask.sink.on_text = [&together, i](std::string_view text) { together[i] += text; };
            ask.done         = [&, i](ChatResult result) {
                const std::lock_guard<std::mutex> lock(mutex);
                ++ended[i];
                results[i] = std::move(result);
            };
            batch.submit(std::move(ask));
        }
        // One more, stopped before it starts: it ends unanswered.
        BatchChat::Ask stopped;
        stopped.messages    = {{"user", "Never mind."}};
        stopped.params      = params;
        stopped.sink.cancel = [] { return true; };
        bool told           = false;
        stopped.done        = [&told](ChatResult result) { told = result.stats.canceled; };
        batch.submit(std::move(stopped));
        // And the convenience, which waits.
        const ChatResult waited = batch.chat({{"user", "Say hello."}}, params, {});
        CHECK(waited.error.empty());
        CHECK(told);
    }
    for (std::size_t i = 0; i < questions.size(); ++i) {
        CHECK_EQ(ended[i], 1);
        CHECK(results[i].error.empty());
        CHECK(!together[i].empty());
        CHECK(results[i].stats.output_tokens > 0);
        CHECK(results[i].stats.output_tokens <= 24);
        // Side by side the last bits of the arithmetic can differ, and a
        // greedy answer with them: said, not failed.
        if (together[i] != alone[i]) {
            std::printf("      differs from alone: \"%s\" against \"%s\"\n", together[i].c_str(), alone[i].c_str());
        }
    }

    // Queued together, the same questions make the same passes, and so get
    // the same answers, however the threads fall.
    const auto queued_together = [&] {
        std::vector<std::string>    said(questions.size());
        std::mutex                  guard;
        std::condition_variable     all_done;
        std::size_t                 done = 0;
        BatchChat                   batch(*model, 4);
        std::vector<BatchChat::Ask> asks;
        for (std::size_t i = 0; i < questions.size(); ++i) {
            BatchChat::Ask ask;
            ask.messages     = {{"user", questions[i]}};
            ask.params       = params;
            ask.sink.on_text = [&said, i](std::string_view text) { said[i] += text; };
            ask.done         = [&](ChatResult) {
                const std::lock_guard<std::mutex> lock(guard);
                ++done;
                all_done.notify_all();
            };
            asks.push_back(std::move(ask));
        }
        batch.submit(std::move(asks));
        std::unique_lock<std::mutex> lock(guard);
        all_done.wait(lock, [&] { return done == questions.size(); });
        return said;
    };
    const std::vector<std::string> first = queued_together();
    CHECK(first == queued_together());

    // The model is the chat's again, its cache as if from cold.
    std::string again;
    ChatSink    sink;
    sink.on_text = [&again](std::string_view text) { again += text; };
    const std::vector<ChatMessage> messages{{"user", questions[0]}};
    model->chat(ChatRequest{messages, params, ""}, sink);
    CHECK_EQ(again, alone[0]);
    llama_log_set(nullptr, nullptr);
}

TEST(an_answer_moved_down_a_slot_goes_on_as_it_would_have) {
    const char* named = std::getenv("CRUCIBLE_TEST_MODEL");
    if (named == nullptr || *named == '\0') {
        return;
    }
    TempDir dir;
    ModelHost host(dir.path() / "llama.log");
    ModelParams params;
    params.model       = named;
    params.path        = named;
    params.n_ctx       = 2 * 2048;
    params.sequences   = 2;
    params.own_caches  = true;
    params.temperature = 0.0F;
    params.max_tokens  = 48;
    std::string  error;
    LoadedModel* model = host.acquire_expert("bench", params, {}, {}, error);
    CHECK(model != nullptr);
    if (model == nullptr) {
        return;
    }
    // The long answer asked second, in the second slot, and moved down when
    // the short one ends; then asked first, where it stays. The passes are
    // the same shape either way, so the answer must be too.
    const auto long_answer = [&](bool second) {
        std::vector<std::string>    said(2);
        BatchChat                   batch(*model, 2);
        std::vector<BatchChat::Ask> asks(2);
        std::mutex                  guard;
        std::condition_variable     all_done;
        int                         done = 0;
        const std::vector<std::string> questions{"Reply with the one word yes.",
                                                 "Write a long story about a lighthouse keeper."};
        for (std::size_t i = 0; i < 2; ++i) {
            const std::size_t at = second ? i : 1 - i;
            asks[at].messages     = {{"user", questions[i]}};
            asks[at].params       = params;
            asks[at].sink.on_text = [&said, i](std::string_view text) { said[i] += text; };
            asks[at].done         = [&](ChatResult) {
                const std::lock_guard<std::mutex> lock(guard);
                ++done;
                all_done.notify_all();
            };
        }
        batch.submit(std::move(asks));
        std::unique_lock<std::mutex> lock(guard);
        all_done.wait(lock, [&] { return done == 2; });
        return said;
    };
    const std::vector<std::string> moved = long_answer(true);
    const std::vector<std::string> stayed = long_answer(false);
    CHECK(moved[0].size() < moved[1].size());
    CHECK_EQ(moved[1], stayed[1]);
    CHECK_EQ(moved[0], stayed[0]);
    llama_log_set(nullptr, nullptr);
}

TEST(a_batch_going_away_tells_every_question_it_ended) {
    const char* named = std::getenv("CRUCIBLE_TEST_MODEL");
    if (named == nullptr || *named == '\0') {
        return;
    }
    TempDir dir;
    ModelHost host(dir.path() / "llama.log");
    ModelParams params;
    params.model       = named;
    params.path        = named;
    params.n_ctx       = 2 * 2048;
    params.sequences   = 2;
    params.own_caches  = true;
    params.temperature = 0.0F;
    params.max_tokens  = 2000;
    std::string  error;
    LoadedModel* model = host.acquire_expert("bench", params, {}, {}, error);
    CHECK(model != nullptr);
    if (model == nullptr) {
        return;
    }
    std::atomic<int> ended{0};
    std::atomic<int> stopped{0};
    {
        BatchChat batch(*model, 2);
        for (int i = 0; i < 6; ++i) {
            BatchChat::Ask ask;
            ask.messages = {{"user", "Write a long story about a lighthouse keeper."}};
            ask.params   = params;
            ask.done     = [&](ChatResult result) {
                ++ended;
                stopped += result.stats.canceled ? 1 : 0;
            };
            batch.submit(std::move(ask));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
    }
    CHECK_EQ(ended.load(), 6);
    CHECK(stopped.load() >= 4);
    llama_log_set(nullptr, nullptr);
}

TEST(a_datasets_pages_on_disk_are_known_by_their_names) {
    // What a run plans its requests around (bench.py, plan): a page kept is
    // read back rather than asked for again, whichever run of whichever size
    // kept it.
    TempDir temp;
    const ScopedDataHome scoped(temp.path());
    const std::filesystem::path folder = bench_rows::folder("openai/gsm8k", "main", "test");
    CHECK(folder.parent_path().filename() == "rows");
    CHECK(bench_rows::kept(folder).empty());   // nothing yet, not even the folder
    std::filesystem::create_directories(folder);
    for (const char* name : {"1000-100.json", "12-63.json", "0-100.json", "1100-100.json.part", "7-0.json",
                             "x-5.json", "5-.json", "-5.json", "5-x.json", "notes.txt"}) {
        std::ofstream(folder / name) << "{\"rows\": []}";
    }
    const std::vector<std::pair<int, int>> pages{{0, 100}, {12, 63}, {1000, 100}};
    CHECK(bench_rows::kept(folder) == pages);
    // Each dataset, config and split in a folder of its own.
    CHECK(bench_rows::folder("openai/gsm8k", "main", "train") != folder);
    CHECK(bench_rows::folder("openai/gsm8k", "socratic", "test") != folder);
}

TEST(a_reply_cut_short_leaves_what_was_read_in_the_cache) {
    // Only where a model is named, as above. A round cut short (Stop, a
    // thought too long, a loop) aborts the decode it is in, and the whole
    // prompt was read again by the next round: a long conversation's worth,
    // forty seconds of it on a processor. What was read stays read.
    const char* named = std::getenv("CRUCIBLE_TEST_MODEL");
    if (named == nullptr || *named == '\0') {
        return;
    }
    TempDir dir;
    ModelHost host(dir.path() / "llama.log");
    ModelParams params;
    params.model      = named;
    params.path       = named;
    params.n_ctx      = 4096;
    params.max_tokens = 64;
    // Read a token at a time, so that a prompt read on from its end and one
    // read from cold go through the same arithmetic. A processor works one
    // token alone out a little differently from the same token among five
    // hundred. That moved SmolLM2-135M's next word by a third of a nat and
    // parted two replies at a near-tie, with the cache as it should be.
    params.n_batch = 1;
    // And the words are drawn, from one seed, rather than the likeliest each
    // time. Every probability counts then, where a cache one token out could
    // leave the likeliest word what it was.
    params.temperature = 1.0F;
    params.top_k       = 0;
    params.top_p       = 1.0F;
    params.min_p       = 0.0F;
    params.seed        = 7;
    std::string  error;
    LoadedModel* model = host.acquire_expert("cut", params, {}, {}, error);
    CHECK(model != nullptr);
    if (model == nullptr) {
        std::printf("      %s\n", error.c_str());
        return;
    }
    std::string question = "Here is a list of fruit:";
    for (int i = 0; i < 20; ++i) {
        question += " apple, pear, plum, fig,";
    }
    question += " Which fruit comes first? Explain at length.";
    const std::vector<ChatMessage> messages{{"user", question}};

    // Cut a few words in, from inside the decode, as Stop does.
    int          words = 0;
    ChatSink     cut;
    cut.on_text = [&words](std::string_view) { ++words; };
    cut.cancel  = [&words] { return words >= 4; };
    const ChatResult first = model->chat(ChatRequest{messages, params, ""}, cut);
    CHECK(first.stats.canceled);
    CHECK(first.stats.prompt_tokens > 150);

    // Asked again, the prompt is read from where the cut left it: all of
    // it, or on a model with a recurrent state, from the checkpoint near its
    // end.
    std::string      after_cut;
    ChatSink         whole;
    whole.on_text = [&after_cut](std::string_view text) { after_cut += text; };
    const ChatResult second = model->chat(ChatRequest{messages, params, ""}, whole);
    CHECK(!second.stats.canceled);
    CHECK(second.stats.prompt_reused + 40 >= second.stats.prompt_tokens);
    // And what it says then, and the time after, is what it says read from
    // cold, word for word: the cache holds every token where it goes.
    ChatSink         cold;
    std::string      fresh;
    std::string      kept;
    whole.on_text = [&kept](std::string_view text) { kept += text; };
    model->chat(ChatRequest{messages, params, ""}, whole);
    host.release_experts();
    LoadedModel* again = host.acquire_expert("cut", params, {}, {}, error);
    CHECK(again != nullptr);
    if (again != nullptr) {
        cold.on_text = [&fresh](std::string_view text) { fresh += text; };
        again->chat(ChatRequest{messages, params, ""}, cold);
        CHECK_EQ(after_cut, fresh);
        CHECK_EQ(kept, fresh);
    }
    llama_log_set(nullptr, nullptr);
}

TEST(what_is_asked_in_passing_and_a_new_chat_leave_the_next_prompt_its_place) {
    // Only where a model is named, as above. One whose cache cannot be cut, as
    // LFM2's and Qwen 3.8's cannot, goes back only to where a checkpoint was
    // taken. There was one, the last prompt's, so after the round that asks
    // what the next step is the whole conversation was read again.
    const char* named = std::getenv("CRUCIBLE_TEST_MODEL");
    if (named == nullptr || *named == '\0') {
        return;
    }
    TempDir dir;
    ModelHost host(dir.path() / "llama.log");
    ModelParams params;
    params.model       = named;
    params.path        = named;
    params.n_ctx       = 4096;
    params.temperature = 0.0F;
    params.max_tokens  = 24;
    std::string  error;
    LoadedModel* model = host.acquire_expert("passing", params, {}, {}, error);
    CHECK(model != nullptr);
    if (model == nullptr) {
        std::printf("      %s\n", error.c_str());
        return;
    }
    const auto ask = [&params](LoadedModel& from, const std::vector<ChatMessage>& messages, bool passing,
                               std::string& said) {
        said.clear();
        ChatSink sink;
        sink.on_text = [&said](std::string_view text) { said += text; };
        return from.chat(ChatRequest{messages, params, "", {}, passing}, sink).stats;
    };
    std::string rules = "You answer questions about this list of fruit:";
    for (int i = 0; i < 120; ++i) {
        rules += i == 60 ? " The code word is kumquat." : " apple, pear, plum, fig,";
    }
    std::vector<ChatMessage> talk{{"system", rules}, {"user", "Which fruit comes first?"}};
    std::string reply;
    ask(*model, talk, false, reply);
    talk.push_back({"assistant", reply});
    talk.push_back({"user", "Right. And which comes after it?"});
    std::vector<ChatMessage> aside = talk;
    aside.back().content += "\n\nBefore you go on, say in one line what is left to do, and nothing else.";
    std::string ignored;
    ask(*model, aside, true, ignored);

    // The conversation goes on without the question, from where it was asked.
    std::string           after;
    const GenerationStats next = ask(*model, talk, false, after);
    CHECK(next.prompt_tokens > 500);
    CHECK(next.prompt_reused + 64 >= next.prompt_tokens);

    // Two more chats under the same rules. The first of them parts from this
    // one after the rules, and the second is read from there.
    ask(*model, {{"system", rules}, {"user", "Name the last fruit."}}, false, ignored);
    std::string           third;
    const std::vector<ChatMessage> other{{"system", rules}, {"user", "What is the code word?"}};
    const GenerationStats again = ask(*model, other, false, third);
    CHECK(again.prompt_reused + 96 >= again.prompt_tokens);

    // With nothing asked in between, the conversation says the same. Only
    // where the same pieces were read, one after another: a prompt read in
    // others comes out a little different in the last places, and a close
    // choice between two words then goes the other way.
    host.release_experts();
    LoadedModel* fresh = host.acquire_expert("passing", params, {}, {}, error);
    CHECK(fresh != nullptr);
    if (fresh != nullptr) {
        ask(*fresh, {talk[0], talk[1]}, false, ignored);
        std::string plain;
        if (ask(*fresh, talk, false, plain).prompt_reused == next.prompt_reused) {
            CHECK_EQ(after, plain);
        }
    }
    // And a chat read on from the rules knows what is in them, if one read
    // from cold does.
    host.release_experts();
    fresh = host.acquire_expert("passing", params, {}, {}, error);
    if (fresh != nullptr) {
        std::string cold;
        CHECK_EQ(ask(*fresh, other, false, cold).prompt_reused, 0);
        CHECK(cold.find("kumquat") == std::string::npos || third.find("kumquat") != std::string::npos);
    }
    llama_log_set(nullptr, nullptr);
}

namespace {

/// A question about a list of fruit long enough to be at least `tokens`
/// tokens of prompt for `model`, whatever its tokenizer makes of it.
std::vector<ChatMessage> fruit_question(const LoadedModel& model, int tokens) {
    std::string list = "Here is a list of fruit:";
    std::vector<ChatMessage> messages{{"user", list + " Which fruit comes first?"}};
    while (model.prompt_tokens(messages) < tokens) {
        for (int i = 0; i < 20; ++i) {
            list += " apple, pear, plum, fig,";
        }
        messages[0].content = list + " Which fruit comes first?";
    }
    return messages;
}

/// A copy of the GGUF at `from`, at `to`, whose file says the model attends
/// both ways, `<arch>.attention.causal` false, as a bidirectional
/// checkpoint's does: every other key and every tensor as they were. Made as
/// test_server.cpp's with_template makes one.
bool attending_both_ways(const std::filesystem::path& from, const std::filesystem::path& to, std::string& error) {
    ggml_context*    data = nullptr;
    gguf_init_params params{};
    params.no_alloc = false;
    params.ctx      = &data;
    gguf_context* read = gguf_init_from_file(from.string().c_str(), params);
    if (read == nullptr) {
        error = "could not read " + from.string();
        return false;
    }
    const std::int64_t arch = gguf_find_key(read, "general.architecture");
    bool               written = false;
    if (arch < 0) {
        error = from.string() + " names no architecture";
    } else {
        gguf_context* made = gguf_init_empty();
        gguf_set_kv(made, read);
        gguf_set_val_bool(made, (std::string(gguf_get_val_str(read, arch)) + ".attention.causal").c_str(), false);
        for (std::int64_t i = 0; i < gguf_get_n_tensors(read); ++i) {
            gguf_add_tensor(made, ggml_get_tensor(data, gguf_get_tensor_name(read, i)));
        }
        written = gguf_write_to_file(made, to.string().c_str(), /*only_meta=*/false);
        gguf_free(made);
        if (!written) {
            error = "could not write " + to.string();
        }
    }
    gguf_free(read);
    ggml_free(data);
    return written;
}

}  // namespace

namespace {

/// A Llama 4 of four small layers with random weights, written to `file`:
/// three that look back to where their own chunk of 8192 tokens began and one
/// that looks at everything, as a real one's take turns. It talks nonsense,
/// and other nonsense after any other prompt, which is what it is for. Its
/// tokens are bytes.
bool write_chunked(const std::filesystem::path& file) {
    constexpr int                  kWidth = 32;
    std::vector<std::string>       tokens{"<unk>", "<s>", "</s>"};
    std::vector<std::int32_t>      types{2, 3, 3};
    for (int byte = 0; byte < 256; ++byte) {
        char name[8];
        std::snprintf(name, sizeof(name), "<0x%02X>", byte);
        tokens.emplace_back(name);
        types.push_back(6);
    }
    ggml_init_params init{};
    init.mem_size = std::size_t{4} << 20;
    ggml_context* ctx  = ggml_init(init);
    gguf_context* gguf = gguf_init_empty();
    std::uint32_t seed = 12345;
    const auto    make = [&](const std::string& name, int rows, int columns) {
        // A matrix of numbers from -0.6 to 0.6, or a norm that changes nothing.
        ggml_tensor* tensor = columns > 0 ? ggml_new_tensor_2d(ctx, GGML_TYPE_F32, rows, columns)
                                          : ggml_new_tensor_1d(ctx, GGML_TYPE_F32, rows);
        ggml_set_name(tensor, name.c_str());
        auto* data = static_cast<float*>(tensor->data);
        for (std::int64_t i = 0; i < ggml_nelements(tensor); ++i) {
            seed    = seed * 1664525U + 1013904223U;
            data[i] = columns > 0 ? 0.6F * (static_cast<float>((seed >> 8) & 0xFFFFU) / 32768.0F - 1.0F) : 1.0F;
        }
        gguf_add_tensor(gguf, tensor);
    };
    const int n_vocab = static_cast<int>(tokens.size());
    make("token_embd.weight", kWidth, n_vocab);
    make("output.weight", kWidth, n_vocab);
    make("output_norm.weight", kWidth, 0);
    for (int layer = 0; layer < 4; ++layer) {
        const std::string block = "blk." + std::to_string(layer) + ".";
        for (const char* name : {"attn_norm", "ffn_norm"}) {
            make(block + name + ".weight", kWidth, 0);
        }
        for (const char* name : {"attn_q", "attn_k", "attn_v", "attn_output", "ffn_gate", "ffn_up", "ffn_down"}) {
            make(block + name + ".weight", kWidth, kWidth);
        }
    }
    gguf_set_val_str(gguf, "general.architecture", "llama4");
    for (const auto& [key, value] : {std::pair<const char*, std::uint32_t>{"context_length", 32768U},
                                     {"embedding_length", kWidth}, {"feed_forward_length", kWidth},
                                     {"expert_feed_forward_length", kWidth}, {"block_count", 4U},
                                     {"attention.head_count", 1U}, {"expert_count", 1U},
                                     {"expert_used_count", 1U}, {"interleave_moe_layer_step", 0U}}) {
        gguf_set_val_u32(gguf, (std::string("llama4.") + key).c_str(), value);
    }
    gguf_set_val_f32(gguf, "llama4.attention.layer_norm_rms_epsilon", 1e-5F);
    std::vector<const char*> names;
    for (const std::string& token : tokens) {
        names.push_back(token.c_str());
    }
    const std::vector<float> scores(tokens.size(), 0.0F);
    gguf_set_val_str(gguf, "tokenizer.ggml.model", "llama");
    gguf_set_arr_str(gguf, "tokenizer.ggml.tokens", names.data(), names.size());
    gguf_set_arr_data(gguf, "tokenizer.ggml.scores", GGUF_TYPE_FLOAT32, scores.data(), scores.size());
    gguf_set_arr_data(gguf, "tokenizer.ggml.token_type", GGUF_TYPE_INT32, types.data(), types.size());
    gguf_set_val_u32(gguf, "tokenizer.ggml.bos_token_id", 1);
    gguf_set_val_u32(gguf, "tokenizer.ggml.eos_token_id", 2);
    const bool written = gguf_write_to_file(gguf, file.string().c_str(), /*only_meta=*/false);
    gguf_free(gguf);
    ggml_free(ctx);
    return written;
}

}  // namespace

TEST(a_chunked_windows_cache_is_read_on_from_anywhere_in_its_last_chunk) {
    // Where a runtime is, as above. A conversation past Llama 4's first chunk
    // whose end is changed is read on from where the change begins. Asked for
    // a whole window before that, it was read again from the start.
    const char* named = std::getenv("CRUCIBLE_TEST_MODEL");
    if (named == nullptr || *named == '\0') {
        return;
    }
    TempDir                     dir;
    const std::filesystem::path file = dir.path() / "chunked.gguf";
    CHECK(write_chunked(file));
    ModelHost   host(dir.path() / "llama.log");
    ModelParams params;
    params.model        = file.string();
    params.path         = file.string();
    params.n_ctx        = 16384;
    params.window_cache = true;
    params.max_tokens   = 48;
    // Drawn from one seed, as above, so that every probability counts.
    params.temperature = 1.0F;
    params.top_k       = 0;
    params.top_p       = 1.0F;
    params.min_p       = 0.0F;
    params.seed        = 7;
    std::string  error;
    LoadedModel* model = nullptr;
    const auto   load  = [&] {
        host.release_experts();
        model = host.acquire_expert("chunked", params, {}, {}, error);
        CHECK(model != nullptr);
        if (model == nullptr) {
            std::printf("      %s\n", error.c_str());
        }
        return model != nullptr;
    };
    if (!load()) {
        return;
    }
    // 12,000 tokens, the first `same` of them the same whatever the rest is.
    const auto said = [&](int same, char rest, int& reused) {
        std::string text;
        for (int i = 0; i < 12000; ++i) {
            text += i < same ? static_cast<char>('a' + (i * 7 + i / 26) % 26) : rest;
        }
        std::string reply;
        ChatSink    sink;
        sink.on_text = [&reply](std::string_view piece) { reply += piece; };
        const std::vector<ChatMessage> messages{{"user", text}};
        const ChatResult result = model->chat(ChatRequest{messages, params, ""}, sink);
        CHECK(result.error.empty());
        CHECK(result.stats.prompt_tokens >= 12000);
        reused = result.stats.prompt_reused;
        return reply;
    };
    int reused = 0;
    said(12000, ' ', reused);
    CHECK_EQ(reused, 0);
    // Changed 700 tokens before its end, in the chunk it ends in.
    const std::string near_the_end = said(11300, '-', reused);
    CHECK(reused >= 11300);
    // Changed before that chunk, whose own the cache has lost the start of.
    const std::string before_it = said(7000, '+', reused);
    CHECK_EQ(reused, 0);
    CHECK(near_the_end != before_it);

    // And each is what it says read from cold.
    if (load()) {
        CHECK_EQ(said(11300, '-', reused), near_the_end);
        CHECK_EQ(reused, 0);
    }
    if (load()) {
        CHECK_EQ(said(7000, '+', reused), before_it);
    }
    host.release_experts();
    llama_log_set(nullptr, nullptr);
}

TEST(a_score_stops_inside_a_decode_and_what_the_delegator_read_outlives_it) {
    // A roster read on the processor is one decode of a second or more, and
    // was asked about only before it and after. Whatever it had been stopped
    // for waited.
    const char* named = std::getenv("CRUCIBLE_TEST_MODEL");
    if (named == nullptr || *named == '\0') {
        return;
    }
    TempDir     dir;
    ModelHost   host(dir.path() / "llama.log");
    ModelParams params;
    params.model = named;
    params.path  = named;
    params.n_ctx = 2048;
    std::string  error;
    LoadedModel* delegator = host.acquire_router(params, {}, {}, error);
    CHECK(delegator != nullptr);
    if (delegator == nullptr) {
        std::printf("    %s\n", error.c_str());
        return;
    }
    std::string roster = "Label the question with its subject.\n";
    for (int i = 0; i < 25; ++i) {
        roster += "Q: what is a prime number? A: Mathematics\n";
    }
    const std::string              question = roster + "Q: why is the sky blue? A:";
    const std::vector<std::string> labels{" Physics", " Mathematics"};
    CHECK(!delegator->has_read());

    std::atomic<int>         looks{0};
    const std::vector<float> stopped =
        delegator->score_labels(question, labels, [&looks] { return ++looks > 8; }, roster);
    CHECK(looks > 8);
    CHECK(stopped.size() == 2 && stopped[0] <= kUnscored && stopped[1] <= kUnscored);
    CHECK(!delegator->has_read());

    // Nothing of it is left in the way of the next.
    const std::vector<float> scored = delegator->score_labels(question, labels, {}, roster);
    CHECK(scored.size() == 2 && scored[0] > kUnscored && scored[1] > kUnscored);
    CHECK(delegator->has_read());

    // Let go and loaded again the same way, it has the roster still. Loaded
    // another way it has nothing.
    host.release_router();
    delegator = host.acquire_router(params, {}, {}, error);
    CHECK(delegator != nullptr && delegator->has_read());
    CHECK(delegator != nullptr && delegator->score_labels(question, labels, {}, roster) == scored);
    host.release_router();
    params.n_ctx = 1024;
    delegator    = host.acquire_router(params, {}, {}, error);
    CHECK(delegator != nullptr && !delegator->has_read());
}

TEST(a_long_prompt_stopped_partway_is_read_again_as_it_is_read_from_cold) {
    // Only where a model is named, as above, with the window cache on: a
    // model with sliding-window layers keeps the window only, as gpt-oss and
    // Gemma 3 can be told to. A prompt of more than two decodes of four
    // micro-batches, stopped between two of its decodes and then inside one,
    // and asked again each time.
    const char* named = std::getenv("CRUCIBLE_TEST_MODEL");
    if (named == nullptr || *named == '\0') {
        return;
    }
    TempDir dir;
    ModelHost host(dir.path() / "llama.log");
    ModelParams params;
    params.model        = named;
    params.path         = named;
    params.n_ctx        = 8192;
    params.window_cache = true;
    params.temperature  = 0.0F;
    params.max_tokens   = 24;
    std::string  error;
    LoadedModel* model = host.acquire_expert("long", params, {}, {}, error);
    CHECK(model != nullptr);
    if (model == nullptr) {
        std::printf("      %s\n", error.c_str());
        return;
    }
    const std::vector<ChatMessage> messages = fruit_question(*model, 4400);
    const auto said = [](std::string& into) {
        ChatSink sink;
        sink.on_text = [&into](std::string_view text) { into += text; };
        return sink;
    };

    // Stopped between two decodes, once the second is read. Nothing was
    // being decoded, so everything read stays read, recurrent state and
    // all, and the prompt asked again is read on from there. Every time
    // Stop is asked is counted, for where the next stop goes.
    long              asked = 0;
    std::vector<long> read_by;   // how many times it had been asked as each decode ended
    ChatSink          counted;
    counted.cancel     = [&] { ++asked; return read_by.size() >= 2; };
    counted.on_reading = [&](float) { read_by.push_back(asked); };
    CHECK(model->chat(ChatRequest{messages, params, ""}, counted).stats.canceled);
    CHECK_EQ(read_by.size(), std::size_t{2});
    if (read_by.size() != 2) {
        return;
    }
    std::string      read_on;
    const ChatResult again = model->chat(ChatRequest{messages, params, ""}, said(read_on));
    CHECK(!again.stats.canceled);
    CHECK(again.stats.prompt_reused * 2 > again.stats.prompt_tokens);

    // Stopped inside the second decode, five eighths of the way through
    // the times Stop was asked during it, which is in its third micro-batch.
    // llama.cpp puts each micro-batch in the cache before it works it out,
    // and takes back only the one it was in when it stopped, so a window
    // cache had lost the window before where the cut went back to, or
    // everything: the next prompt was read from position 0.
    host.release_experts();
    model = host.acquire_expert("long", params, {}, {}, error);
    CHECK(model != nullptr);
    if (model == nullptr) {
        return;
    }
    const long stop_at = read_by[0] + 1 + (read_by[1] - read_by[0] - 1) * 5 / 8;
    long       asked_now = 0;
    int        decodes   = 0;
    ChatSink   cut;
    cut.cancel     = [&] { return ++asked_now >= stop_at; };
    cut.on_reading = [&](float) { ++decodes; };
    CHECK(model->chat(ChatRequest{messages, params, ""}, cut).stats.canceled);
    CHECK_EQ(decodes, 1);
    std::string after_cut;
    CHECK(!model->chat(ChatRequest{messages, params, ""}, said(after_cut)).stats.canceled);

    // What it says each time is what it says read from cold: read on from
    // the same places, word for word.
    host.release_experts();
    model = host.acquire_expert("long", params, {}, {}, error);
    CHECK(model != nullptr);
    if (model != nullptr) {
        std::string fresh;
        model->chat(ChatRequest{messages, params, ""}, said(fresh));
        CHECK_EQ(read_on, fresh);
        CHECK_EQ(after_cut, fresh);
    }
    llama_log_set(nullptr, nullptr);
}

TEST(a_model_that_attends_both_ways_reads_a_prompt_longer_than_a_micro_batch) {
    // Only where a model is named, as above: a copy of it whose file says it
    // attends both ways. llama.cpp reads each decode of such a model in one
    // micro-batch and asserts that none is larger, and a decode of four ended
    // the program on any prompt of more than 512 tokens.
    const char* named = std::getenv("CRUCIBLE_TEST_MODEL");
    if (named == nullptr || *named == '\0') {
        return;
    }
    std::error_code ec;
    if (std::filesystem::file_size(named, ec) > (std::uintmax_t{2} << 30) || ec) {
        std::printf("      skipped: %s is %s to copy\n", named, ec ? "not there" : "too large");
        return;
    }
    TempDir                     dir;
    const std::filesystem::path both = dir.path() / "both-ways.gguf";
    std::string                 error;
    CHECK(attending_both_ways(named, both, error));
    if (!error.empty()) {
        std::printf("      %s\n", error.c_str());
        return;
    }
    ModelHost host(dir.path() / "llama.log");
    ModelParams params;
    params.model       = both.string();
    params.path        = both.string();
    params.n_ctx       = 4096;
    params.temperature = 0.0F;
    params.max_tokens  = 8;
    LoadedModel* model = host.acquire_expert("both", params, {}, {}, error);
    CHECK(model != nullptr);
    if (model == nullptr) {
        std::printf("      %s\n", error.c_str());
        return;
    }
    const std::vector<ChatMessage> messages = fruit_question(*model, 1200);
    const ChatResult               first    = model->chat(ChatRequest{messages, params, ""}, ChatSink{});
    CHECK(first.stats.prompt_tokens >= 1200);
    // Read whole: asked again, all of it but the end is kept.
    const ChatResult second = model->chat(ChatRequest{messages, params, ""}, ChatSink{});
    CHECK(second.stats.prompt_reused * 2 > second.stats.prompt_tokens);
    llama_log_set(nullptr, nullptr);
}
