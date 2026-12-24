// SPDX-License-Identifier: MIT
//
// What a model takes of a card: what its header says of it, when that is
// believed, and what becomes of an answer on a card that had no room after
// all.
#include "test_helpers.hpp"

#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <ggml.h>
#include <gguf.h>

#include "crucible/config/gpu_policy.hpp"
#include "crucible/llm/decode.hpp"
#include "crucible/llm/loaded_model.hpp"
#include "crucible/llm/model_host.hpp"
#include "crucible/llm/model_shape.hpp"
#include "crucible/runtime/devices.hpp"
#include "scripted_model.hpp"

namespace {

constexpr std::uint64_t kMib = 1ULL << 20;

/// A model's header, and a hole in the disk where its weights would be.
struct Header {
    struct Tensor {
        std::string  name;
        std::int64_t across;
        std::int64_t down;
    };
    std::string                                                     arch;
    std::vector<std::pair<std::string, std::uint32_t>>              keys;
    std::vector<std::pair<std::string, std::vector<std::uint32_t>>> lists;
    std::vector<Tensor>                                             tensors;

    ModelShape shape(const std::filesystem::path& file) const {
        ggml_init_params init{};
        init.mem_size = (tensors.size() + 4) * ggml_tensor_overhead();
        init.no_alloc = true;
        ggml_context* ctx  = ggml_init(init);
        gguf_context* gguf = gguf_init_empty();
        gguf_set_val_str(gguf, "general.architecture", arch.c_str());
        for (const auto& [key, value] : keys) {
            gguf_set_val_u32(gguf, (key.find("split.") == 0 ? key : arch + "." + key).c_str(), value);
        }
        for (const auto& [key, values] : lists) {
            gguf_set_arr_data(gguf, (arch + "." + key).c_str(), GGUF_TYPE_UINT32, values.data(), values.size());
        }
        std::uint64_t weights = 0;
        for (const Tensor& one : tensors) {
            ggml_tensor* tensor = ggml_new_tensor_2d(ctx, GGML_TYPE_F16, one.across, one.down);
            ggml_set_name(tensor, one.name.c_str());
            gguf_add_tensor(gguf, tensor);
            weights += GGML_PAD(ggml_nbytes(tensor), GGUF_DEFAULT_ALIGNMENT);
        }
        gguf_write_to_file(gguf, file.string().c_str(), /*only_meta=*/true);
        std::filesystem::resize_file(file, gguf_get_meta_size(gguf) + weights);
        gguf_free(gguf);
        ggml_free(ctx);
        return read_model_shape(file);
    }

    /// A transformer of `layers` blocks, `heads` heads of 64, each block
    /// weighing about `mib`.
    static Header plain(std::uint32_t layers, std::uint32_t heads, std::int64_t mib) {
        Header header;
        header.arch = "llama";
        header.keys = {{"block_count", layers}, {"embedding_length", heads * 64}, {"attention.head_count", heads},
                       {"vocab_size", 1000}};
        header.tensors.push_back({"token_embd.weight", heads * 64, 1000});
        header.tensors.push_back({"output.weight", heads * 64, 1000});
        for (std::uint32_t i = 0; i < layers; ++i) {
            const std::string block = "blk." + std::to_string(i) + ".";
            for (const char* name : {"attn_q.weight", "attn_k.weight", "attn_v.weight"}) {
                header.tensors.push_back({block + name, heads * 64, heads * 64});
            }
            header.tensors.push_back({block + "ffn_up.weight", 1024, mib * 512});
        }
        return header;
    }
};

ComputeDevice card(int index, std::uint64_t free_mib) {
    ComputeDevice gpu;
    gpu.index        = index;
    gpu.name         = "CUDA" + std::to_string(index);
    gpu.backend      = "CUDA";
    gpu.description  = "Card " + std::to_string(index);
    gpu.memory_total = 24576 * kMib;
    gpu.memory_free  = free_mib * kMib;
    return gpu;
}

}  // namespace

// ---------------------------------------------------------------------------
// What the header says
// ---------------------------------------------------------------------------

TEST(what_a_card_works_in_grows_with_the_context) {
    ModelShape shape;
    shape.known        = true;
    shape.kv_per_token = 1024;
    shape.heads        = 16;
    // Two bytes a cell, for each of the 512 tokens a card computes at once:
    // more of them in a batch are read in more passes.
    CHECK_EQ(shape.mask_bytes(131072, 512, 0, true), 128 * kMib);
    CHECK_EQ(shape.mask_bytes(131072, 2048, 0, true), 128 * kMib);
    CHECK_EQ(shape.mask_bytes(131072, 256, 0, true), 64 * kMib);
    // Over several cards llama.cpp keeps four of what a graph is given.
    CHECK_EQ(shape.working_bytes(131072, 512, 0, true, 4) - shape.working_bytes(131072, 512, 0, true, 1), 3 * 128 * kMib);
    CHECK_EQ(input_copies(1, true), 1);
    CHECK_EQ(input_copies(3, true), 4);
    CHECK_EQ(input_copies(3, false), 1);
    // Without flash attention the mask is twice as wide, and every head
    // writes its scores out beside it.
    CHECK_EQ(shape.mask_bytes(8192, 512, 0, false), (1 + 16) * 8192ULL * 512 * 4);
    // A model with sliding-window layers has a second mask, as wide as they keep.
    shape.sliding_kv_per_token = 512;
    CHECK_EQ(shape.mask_bytes(131072, 512, 0, true), 256 * kMib);
    CHECK_EQ(shape.mask_bytes(131072, 512, 1024, true), 129 * kMib);
    // And one with no cache attends over nothing that is kept.
    CHECK_EQ(ModelShape{}.mask_bytes(8192, 512, 0, true), std::uint64_t{0});
}

TEST(room_is_kept_for_the_outputs_a_pass_asks_for) {
    ModelShape shape;
    shape.vocab = 200000;
    CHECK_EQ(shape.logit_bytes(1), std::uint64_t{200000} * 4);
    // Side by side, the tokens of a roster's labels.
    CHECK_EQ(shape.logit_bytes(17), std::uint64_t{200000} * 4 * static_cast<std::uint64_t>(outputs_at_once(17)));
    CHECK(outputs_at_once(17) >= 17);
    CHECK(outputs_at_once(200) >= 200);
}

TEST(a_model_that_does_not_say_how_many_heads_cache_has_them_all_cache) {
    // Pythia. llama.cpp takes the heads there are, and the cache was counted
    // as nothing.
    TempDir dir;
    Header  header;
    header.arch    = "gptneox";
    header.keys    = {{"block_count", 2}, {"embedding_length", 768}, {"attention.head_count", 12}};
    header.tensors = {{"token_embd.weight", 768, 100}, {"output.weight", 768, 100},
                      {"blk.0.attn_qkv.weight", 768, 2304}, {"blk.1.attn_qkv.weight", 768, 2304}};
    CHECK_EQ(header.shape(dir.path() / "neox.gguf").kv_per_token, std::uint64_t{2} * 12 * (64 + 64) * 2);
}

TEST(latent_attention_caches_one_row_a_token) {
    // DeepSeek's, in pieces, none of them called attn_k.
    TempDir dir;
    Header  header;
    header.arch = "deepseek2";
    header.keys = {{"block_count", 1}, {"embedding_length", 2048}, {"attention.head_count", 32},
                   {"attention.head_count_kv", 1}, {"attention.key_length", 576}, {"attention.value_length", 512},
                   {"attention.key_length_mla", 256}, {"attention.value_length_mla", 192}};
    header.tensors = {{"token_embd.weight", 2048, 100}, {"output.weight", 2048, 100},
                      {"blk.0.attn_q_a.weight", 2048, 1536}, {"blk.0.attn_q_b.weight", 1536, 8192},
                      {"blk.0.attn_kv_a_mqa.weight", 2048, 576}, {"blk.0.attn_k_b.weight", 256, 128},
                      {"blk.0.attn_v_b.weight", 512, 192}};
    CHECK_EQ(header.shape(dir.path() / "latent.gguf").kv_per_token, std::uint64_t{576} * 2);
    // The older files of the same architecture keep whole keys and values.
    header.keys.resize(header.keys.size() - 2);
    CHECK_EQ(header.shape(dir.path() / "older.gguf").kv_per_token, std::uint64_t{576 + 512} * 2);
}

TEST(layers_that_read_an_earlier_cache_have_none_of_their_own) {
    TempDir dir;
    Header  header = Header::plain(8, 4, 1);
    header.arch    = "gemma4";
    const std::uint64_t each = 2 * 4 * 64 * 2;
    CHECK_EQ(header.shape(dir.path() / "own.gguf").kv_per_token, 8 * each);
    CHECK(!header.shape(dir.path() / "own.gguf").shared_caches);

    header.keys.push_back({"attention.shared_kv_layers", 3});
    const ModelShape shared = header.shape(dir.path() / "shared.gguf");
    CHECK_EQ(shared.kv_per_token, 5 * each);
    CHECK_EQ(shared.units[4].kv_per_token, each);
    CHECK_EQ(shared.units[5].kv_per_token, std::uint64_t{0});
    CHECK(shared.shared_caches);

    // Or as a map, from each to the one it reads.
    header.keys.pop_back();
    header.lists = {{"attention.kv_source_map", {0, 1, 2, 2, 4, 4, 4, 7}}};
    CHECK_EQ(header.shape(dir.path() / "map.gguf").kv_per_token, 5 * each);
}

TEST(every_table_the_input_is_looked_up_in_stays_in_system_memory) {
    TempDir dir;
    Header  header = Header::plain(2, 4, 1);
    header.tensors.push_back({"per_layer_token_embd.weight", 4096, 1000});
    const ModelShape shape = header.shape(dir.path() / "tables.gguf");
    CHECK_EQ(shape.host_weights, std::uint64_t{256 + 4096} * 1000 * 2);
    CHECK_EQ(shape.tied_weights, std::uint64_t{0});

    // With no output table the embedding is one, on the card as well. The
    // other table is not.
    header.tensors.erase(header.tensors.begin() + 1);
    const ModelShape tied = header.shape(dir.path() / "tied.gguf");
    CHECK_EQ(tied.host_weights, shape.host_weights);
    CHECK_EQ(tied.tied_weights, std::uint64_t{256} * 1000 * 2);
    CHECK_EQ(tied.units.back().weights, tied.tied_weights);
}

// ---------------------------------------------------------------------------
// And when it is believed
// ---------------------------------------------------------------------------

TEST(a_card_full_to_the_brim_is_not_called_enough) {
    // What ended the program: 24 blocks of gpt-oss-20b's size over two cards
    // at 128K. With 512 MiB a card for everything a card works in, this fits.
    // Its masks are 128 MiB, and there are four of each.
    TempDir dir;
    ModelParams params;
    params.path         = (dir.path() / "full.gguf").string();
    params.n_ctx        = 131072;
    params.tensor_split = {1.0F, 1.0F};
    const ModelShape shape = Header::plain(24, 8, 400).shape(params.path);
    const std::uint64_t half = shape.resident_bytes(params.n_ctx) / 2 / kMib;
    const std::vector<ComputeDevice> tight = {card(0, half + 900), card(1, half + 900)};
    CHECK(!detail::header_says(tight, params).shortfall.empty());
    params.n_ctx = 131072 / 4;   // a fourth of the masks, and of the cache
    CHECK(detail::header_says(tight, params).shortfall.empty());
}

TEST(a_header_says_when_it_is_sure) {
    TempDir dir;
    ModelParams params;
    params.path         = (dir.path() / "plain.gguf").string();
    params.n_ctx        = 8192;
    params.tensor_split = {1.0F};
    const Header        plain = Header::plain(10, 8, 100);
    const ModelShape    shape = plain.shape(params.path);
    const std::uint64_t whole = shape.resident_bytes(params.n_ctx) / kMib;

    // Room for a card without flash attention and as much again as is set
    // aside for the rest: yes. More in weights than there is: no.
    detail::HeaderSays says = detail::header_says({card(0, whole + 3000)}, params);
    CHECK(says.shortfall.empty());
    CHECK(says.sure);
    says = detail::header_says({card(0, 500)}, params);
    CHECK(!says.shortfall.empty());
    CHECK(says.sure);
    // Between the two, whatever it says, llama.cpp is asked.
    for (const std::uint64_t free : {whole + 100, whole + 800}) {
        CHECK(!detail::header_says({card(0, free)}, params).sure);
    }
    // Layers left to the processor are no weights of the card's.
    params.n_gpu_layers = 2;
    CHECK(!detail::header_says({card(0, 500)}, params).sure);
    params.n_gpu_layers = -1;

    // And where a model works in ways its header does not tell, it is asked
    // with any amount of room.
    const auto sure = [&](Header header, std::size_t cards) {
        header.shape(params.path);
        params.tensor_split.assign(cards, 1.0F);
        std::vector<ComputeDevice> gpus;
        for (std::size_t i = 0; i < cards; ++i) {
            gpus.push_back(card(static_cast<int>(i), whole + 20000));
        }
        return detail::header_says(gpus, params).sure;
    };
    CHECK(sure(plain, 1));
    CHECK(sure(plain, 2));
    Header looped = plain;
    looped.keys.insert(looped.keys.end(), {{"loop.count", 2}, {"loop.start", 2}, {"loop.end", 6}});
    CHECK(!sure(looped, 1));
    Header parts = plain;
    parts.keys.push_back({"split.count", 3});
    CHECK(!sure(parts, 1));
    Header shared = plain;
    shared.arch   = "gemma4";
    shared.keys.push_back({"attention.shared_kv_layers", 4});
    CHECK(sure(shared, 1));
    CHECK(!sure(shared, 2));   // a cache is copied to the card that reads it
}

TEST(a_model_one_card_holds_is_planned_for_one) {
    // Four copies of the masks are what several cards cost, so a model is
    // asked of one with one.
    TempDir dir;
    ModelParams params;
    params.path  = (dir.path() / "one.gguf").string();
    params.n_ctx = 65536;
    const std::uint64_t whole = Header::plain(10, 8, 100).shape(params.path).resident_bytes(params.n_ctx) / kMib;
    // 64 MiB of masks, beside 512 for the rest: 576 once, 768 four times.
    const std::vector<ComputeDevice> cards = {card(0, whole + 576 + kCardHeadroom / kMib + 64), card(1, 20000)};
    const GpuPlan plan = plan_from_header(GpuSplitMode::Priority, cards, {0, 1}, 0, params);
    CHECK_EQ(plan.split.size(), std::size_t{2});
    CHECK(plan.split[0] > 0.0F);
    CHECK_EQ(plan.split[1], 0.0F);
}

TEST(what_to_do_about_it_is_what_can_be_done) {
    TempDir dir;
    ModelParams params;
    params.path         = (dir.path() / "advice.gguf").string();
    params.n_ctx        = 8192;
    params.tensor_split = {1.0F};
    Header::plain(10, 8, 100).shape(params.path);
    // Turning a setting off is no help with the setting off.
    CHECK(detail::header_says({card(0, 500)}, params).shortfall.find("VRAM only") == std::string::npos);
    params.vram_only = true;
    CHECK(detail::header_says({card(0, 500)}, params).shortfall.find("VRAM only") != std::string::npos);
}

// ---------------------------------------------------------------------------
// A card that gives up
// ---------------------------------------------------------------------------

namespace {

/// A context nothing is asked of but its address.
llama_context* stand_in() {
    static int here = 0;
    return reinterpret_cast<llama_context*>(&here);
}

}  // namespace

TEST(a_card_that_gives_up_ends_the_pass_and_not_the_program) {
    llama_context* const ctx = stand_in();
    CHECK(gave_up(ctx).empty());
    CHECK_EQ(on_card(ctx, [] { return 7; }), 7);
    // Vulkan throws.
    CHECK_EQ(on_card(ctx, []() -> std::int32_t { throw std::runtime_error("vk::Device::allocateMemory: ErrorOutOfDeviceMemory"); }), -1);
    CHECK_EQ(gave_up(ctx), std::string("the graphics card ran out of memory"));
    // Nothing more is computed on it, and it is asked nothing.
    bool asked = false;
    CHECK_EQ(on_card(ctx, [&] { asked = true; return 0; }), -1);
    CHECK(!asked);
    // Another is not taken for it.
    int other = 0;
    CHECK(gave_up(reinterpret_cast<llama_context*>(&other)).empty());
}

#if !defined(_WIN32)
TEST(what_ggml_ends_the_program_over_ends_the_pass) {
    // Through ggml's own abort, from a file of a card's backend. What CUDA
    // said is in the line before, and the abort's own says nothing.
    listen_for_aborts();
    int            place = 0;
    llama_context* ctx   = reinterpret_cast<llama_context*>(&place);
    CHECK_EQ(on_card(ctx, []() -> std::int32_t {
                 reported_errors().emplace_back("ggml_cuda: CUDA error: out of memory\n");
                 ggml_abort("/a/llama-src/ggml/src/ggml-cuda/ggml-cuda.cu", 119, "CUDA error");
             }), -1);
    CHECK_EQ(gave_up(ctx), std::string("the graphics card ran out of memory"));

    // Something else than memory is said as it was.
    int            second = 0;
    llama_context* next   = reinterpret_cast<llama_context*>(&second);
    CHECK_EQ(on_card(next, []() -> std::int32_t {
                 ggml_abort("/a/llama-src/src/llama-graph.cpp", 12, "GGML_ASSERT(%s) failed", "rows");
             }), -1);
    CHECK(gave_up(next).find("llama-graph.cpp:12: GGML_ASSERT(rows) failed") != std::string::npos);
}
#endif

MODEL_TEST(a_pass_that_asks_for_more_than_there_is_room_for_is_not_read) {
    // llama.cpp ends the program over one.
    TempDir         dir;
    const ModelHost host(dir.path() / "llama.log");
    const std::string file = (dir.path() / "scripted.gguf").string();
    CHECK((ScriptedModel{{"Yes"}, {}}.write(file)));
    llama_model*  model = llama_model_load_from_file(file.c_str(), llama_model_default_params());
    CHECK(model != nullptr);
    llama_context_params room = llama_context_default_params();
    room.n_ctx         = 256;
    room.n_outputs_max = 1;
    llama_context* ctx = llama_init_from_model(model, room);
    CHECK(ctx != nullptr);
    {
        Batch batch(ctx);
        batch.add(0, 0, 0, true);
        batch.add(0, 1, 0, true);
        CHECK_EQ(batch.read(), -1);
        batch.clear();
        batch.add(0, 0, 0, false);
        batch.add(0, 1, 0, true);
        CHECK_EQ(batch.read(), 0);
    }
    free_context(ctx);
    llama_model_free(model);
    llama_log_set(nullptr, nullptr);
}
