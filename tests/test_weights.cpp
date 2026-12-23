// SPDX-License-Identifier: MIT
//
// Reading a model's weights onto every card at once (llm/weights.hpp).
#include "test_helpers.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <set>
#include <string>
#include <vector>

#include <ggml-alloc.h>
#include <ggml-backend.h>
#include <ggml.h>
#include <llama.h>

#include "crucible/llm/model_host.hpp"
#include "crucible/llm/weights.hpp"

using namespace crucible;
using weights::Piece;
using weights::Stretch;
using weights::Weight;

namespace {

Weight weight_at(std::uint64_t file, std::uint64_t offset, std::uint64_t size) {
    return Weight{nullptr, file, offset, size};
}

/// Whether every byte of every weight is in exactly one piece, each where the
/// file has it, and no stretch is longer than `most`.
bool covers(const std::vector<Weight>& all, const std::vector<Stretch>& stretches, std::uint64_t most) {
    std::vector<std::vector<int>> seen;
    for (const Weight& one : all) {
        seen.emplace_back(static_cast<std::size_t>(one.size), 0);
    }
    for (const Stretch& stretch : stretches) {
        if (stretch.size == 0 || stretch.size > most) {
            return false;
        }
        for (const Piece& piece : stretch.pieces) {
            const Weight& of = all[piece.weight];
            if (stretch.file != of.file || stretch.offset + piece.from != of.offset + piece.at
                || piece.from + piece.size > stretch.size || piece.at + piece.size > of.size) {
                return false;
            }
            for (std::uint64_t i = 0; i < piece.size; ++i) {
                ++seen[piece.weight][static_cast<std::size_t>(piece.at + i)];
            }
        }
    }
    return std::all_of(seen.begin(), seen.end(), [](const std::vector<int>& bytes) {
        return std::all_of(bytes.begin(), bytes.end(), [](int times) { return times == 1; });
    });
}

}  // namespace

TEST(weights_are_cut_into_stretches_that_hold_each_byte_once) {
    // Small ones side by side share a stretch, whatever order they came in.
    const std::vector<Weight> small{weight_at(0, 300, 100), weight_at(0, 0, 100), weight_at(0, 128, 100)};
    CHECK_EQ(weights::stretches_of(small, 4096).size(), std::size_t{1});
    CHECK(covers(small, weights::stretches_of(small, 4096), 4096));

    // A large one is cut over several, and what follows it goes on in the last.
    const std::vector<Weight> large{weight_at(0, 64, 10000), weight_at(0, 10064, 50)};
    const std::vector<Stretch> cut = weights::stretches_of(large, 4096);
    CHECK_EQ(cut.size(), std::size_t{3});
    CHECK_EQ(cut.back().pieces.size(), std::size_t{2});
    CHECK(covers(large, cut, 4096));

    // One that fills a stretch to its last byte leaves no room for the next.
    const std::vector<Weight> exact{weight_at(0, 0, 4096), weight_at(0, 4096, 1), weight_at(0, 4097, 4096)};
    CHECK(covers(exact, weights::stretches_of(exact, 4096), 4096));

    // Another file, and one far along in the same file, start their own.
    const std::vector<Weight> apart{weight_at(1, 0, 10), weight_at(0, 0, 10), weight_at(0, 50'000'000, 10)};
    CHECK_EQ(weights::stretches_of(apart, 64ULL << 20).size(), std::size_t{3});
    CHECK(covers(apart, weights::stretches_of(apart, 64ULL << 20), 64ULL << 20));

    // The same bytes wanted twice, as a model whose embeddings are its output
    // too wants them, are read twice.
    const std::vector<Weight> twice{weight_at(0, 0, 9000), weight_at(0, 0, 9000)};
    CHECK(covers(twice, weights::stretches_of(twice, 4096), 4096));

    CHECK(weights::stretches_of({}, 4096).empty());
    CHECK(weights::stretches_of({weight_at(0, 8, 0)}, 4096).empty());
}

TEST(memory_for_a_card_to_read_comes_in_pieces_while_its_weights_are_placed) {
    // The processor's own kind stands in for a card's: what is asked of
    // either is up to the largest block it says it comes in.
    ggml_backend_buffer_type_t kind = ggml_backend_cpu_buffer_type();
    // Eight weights of 20 MiB, and one of 100 that no piece holds.
    const auto largest = [kind](std::size_t& blocks) {
        ggml_init_params room{};
        room.mem_size    = ggml_tensor_overhead() * 16;
        room.no_alloc    = true;
        ggml_context* of = ggml_init(room);
        for (int i = 0; i < 8; ++i) {
            ggml_new_tensor_1d(of, GGML_TYPE_I8, 20LL << 20);
        }
        ggml_tensor*          big    = ggml_new_tensor_1d(of, GGML_TYPE_I8, 100LL << 20);
        ggml_backend_buffer_t buffer = ggml_backend_alloc_ctx_tensors_from_buft(of, kind);
        CHECK(buffer != nullptr);
        std::set<ggml_backend_buffer_t> all;
        std::size_t                     most = 0;
        for (ggml_tensor* one = ggml_get_first_tensor(of); one != nullptr; one = ggml_get_next_tensor(of, one)) {
            CHECK(one->data != nullptr);
            all.insert(one->buffer);
            most = std::max(most, one == big ? 0 : ggml_backend_buffer_get_size(one->buffer));
        }
        blocks = all.size();
        ggml_backend_buffer_free(buffer);
        ggml_free(of);
        return most;
    };
    std::size_t blocks = 0;
    CHECK(largest(blocks) >= std::size_t{260} << 20);
    CHECK_EQ(blocks, std::size_t{1});
    {
        // Named twice, as two cards of one maker name theirs.
        const weights::PinnedInPieces pieces({kind, nullptr, kind});
        CHECK(largest(blocks) <= std::size_t{64} << 20);
        CHECK_EQ(blocks, std::size_t{4});
        {
            const weights::PinnedInPieces within({kind});
        }
        CHECK(largest(blocks) <= std::size_t{64} << 20);
    }
    // And as it was after, for whatever else asks for some.
    CHECK(largest(blocks) >= std::size_t{260} << 20);
    CHECK_EQ(blocks, std::size_t{1});
}

TEST(the_weights_loaded_are_the_ones_in_the_file) {
    // Only where a model is named: CRUCIBLE_TEST_MODEL, a small GGUF. Every
    // weight is read back from where it was put and held against the file,
    // on the cards when a runtime for them is in and in memory when not.
    const char* named = std::getenv("CRUCIBLE_TEST_MODEL");
    if (named == nullptr || *named == '\0' || !weights::available()) {
        return;
    }
    TempDir   dir;
    ModelHost host(dir.path() / "llama.log");
    for (const bool cached : {false, true}) {
        float                   furthest = 0.0F;
        weights::Loader         loader(named, cached, [&furthest](float done) { furthest = std::max(furthest, done); }, {});
        llama_model_params      params = llama_model_default_params();
        params.load_mode               = LLAMA_LOAD_MODE_NONE;
        params.n_gpu_layers            = -1;
        // Not into the processor's buffers that rearrange what they are given,
        // which cannot be read back. They are loaded below.
        params.use_extra_bufts = false;
        llama_model* model = llama_model_load_from_file(named, params);
        CHECK(model != nullptr);
        CHECK(loader.used());
        CHECK_EQ(loader.error(), std::string());
        CHECK(furthest > 0.99F);
        std::ifstream file(named, std::ios::binary);
        std::size_t   wrong = 0;
        for (const Weight& one : loader.given()) {
            std::vector<char> here(static_cast<std::size_t>(one.size));
            std::vector<char> there(static_cast<std::size_t>(one.size));
            ggml_backend_tensor_get(one.tensor, here.data(), 0, here.size());
            file.seekg(static_cast<std::streamoff>(one.offset));
            file.read(there.data(), static_cast<std::streamsize>(there.size()));
            wrong += here == there ? 0 : 1;
        }
        CHECK(loader.given().size() > 10);
        CHECK_EQ(wrong, std::size_t{0});
        std::printf("      %zu weights, %s\n", loader.given().size(), loader.said().c_str());
        llama_model_free(model);
    }
    {
        weights::Loader    loader(named, false, {}, {});
        llama_model_params params = llama_model_default_params();
        params.load_mode          = LLAMA_LOAD_MODE_NONE;
        params.n_gpu_layers       = 0;
        llama_model* model        = llama_model_load_from_file(named, params);
        CHECK(model != nullptr);
        CHECK_EQ(loader.error(), std::string());
        std::printf("      on the processor: %s\n", loader.said().c_str());
        llama_model_free(model);
    }
    // Stopped partway, it is no model and no error.
    weights::Loader loader(named, false, {}, [] { return true; });
    llama_model_params params = llama_model_default_params();
    params.load_mode          = LLAMA_LOAD_MODE_NONE;
    CHECK(llama_model_load_from_file(named, params) == nullptr);
    CHECK_EQ(loader.error(), std::string());
    llama_log_set(nullptr, nullptr);
}
