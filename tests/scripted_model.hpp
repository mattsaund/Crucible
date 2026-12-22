// SPDX-License-Identifier: MIT
//
// A model that says what it is told to, a token at a time.
//
// Some of what a reply can do wrong only happens inside the loop that writes
// it, with tokens a real model writes once in four runs: an end of turn
// spelled out in seven pieces, a broken header in gpt-oss's format. This is a
// GGUF of a few hundred kilobytes that writes exactly those, whatever it is
// asked, greedy and the same on every machine: a GPT-2 of one layer with
// nothing in it, whose embeddings say which step of the script it is at and
// whose output matrix is the script.
//
// It needs a runtime to be loaded with, so what uses it runs where
// CRUCIBLE_TEST_MODEL names a model, which is where there is one.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <vector>

#include <ggml.h>
#include <gguf.h>

/// Gemma 2's chat template, which has no system role, calls the assistant the
/// model and ends every turn with <end_of_turn>: the one BharatGPT carries
/// over Gemma 4's vocabulary, which has no such token. Nor has any of these
/// unless it is told to.
inline constexpr const char* kGemma2Template =
    "{{ bos_token }}{% for message in messages %}{{ '<start_of_turn>' + ('model' if message['role'] == 'assistant' "
    "else message['role']) + '\\n' + message['content'] | trim + '<end_of_turn>\\n' }}{% endfor %}"
    "{% if add_generation_prompt %}{{ '<start_of_turn>model\\n' }}{% endif %}";

struct ScriptedModel {
    /// Its reply, a token each, and then the end of the reply.
    std::vector<std::string> says;

    /// Its chat template, or empty for none.
    std::string chat_template;

    /// Which of its tokens are special, as <|end|> is, rather than words.
    std::set<std::string> special = {};

    /// Tokens it has and does not say.
    std::vector<std::string> knows = {};

    /// How many tokens of prompt its reply starts after. Zero for any prompt:
    /// each token of the reply is then told from the one before it, so no
    /// token can come twice, and the prompt must not end in one of them.
    int after = 0;

    /// Written to `file`. False, and said, when it could not be.
    bool write(const std::filesystem::path& file) const {
        // The vocabulary: the three every one of these has, a token for each
        // byte, which is what the prompt is read as, and the script's own.
        std::vector<std::string>  tokens{"<unk>", "<s>", "</s>"};
        std::vector<std::int32_t> types{2, 3, 3};
        for (int byte = 0; byte < 256; ++byte) {
            char name[8];
            std::snprintf(name, sizeof(name), "<0x%02X>", byte);
            tokens.emplace_back(name);
            types.push_back(6);
        }
        std::map<std::string, int> known;
        const auto                 add = [&](const std::string& text) {
            if (known.emplace(text, static_cast<int>(tokens.size())).second) {
                // A space is written as the lower one eighth block.
                std::string spelled;
                for (const char c : text) {
                    spelled += c == ' ' ? std::string("\xE2\x96\x81") : std::string(1, c);
                }
                tokens.push_back(spelled);
                types.push_back(special.count(text) != 0 ? 3 : 1);
            }
            return known[text];
        };
        std::vector<int> script;
        for (const std::string& text : says) {
            script.push_back(add(text));
        }
        script.push_back(2);   // </s>
        for (const std::string& text : knows) {
            add(text);
        }

        constexpr int kPositions = 4096;
        const int     steps      = static_cast<int>(script.size());
        const int     width      = std::max(steps, 4);   // a step each, and enough of them to normalize
        const int     n_vocab    = static_cast<int>(tokens.size());

        ggml_init_params init{};
        init.mem_size = static_cast<std::size_t>(width) * static_cast<std::size_t>(2 * n_vocab + kPositions + 8 * width + 64)
                            * sizeof(float)
                        + 64 * ggml_tensor_overhead();
        ggml_context* ctx  = ggml_init(init);
        gguf_context* gguf = gguf_init_empty();
        const auto    make = [&](const char* name, int rows, int columns, float value) {
            ggml_tensor* tensor = columns > 0 ? ggml_new_tensor_2d(ctx, GGML_TYPE_F32, rows, columns)
                                              : ggml_new_tensor_1d(ctx, GGML_TYPE_F32, rows);
            ggml_set_name(tensor, name);
            auto* data = static_cast<float*>(tensor->data);
            std::fill(data, data + ggml_nelements(tensor), value);
            gguf_add_tensor(gguf, tensor);
            return data;
        };

        // Which step it is at, from the token just read or from where it is.
        float* by_token    = make("token_embd.weight", width, n_vocab, 0.0F);
        float* by_position = make("position_embd.weight", width, kPositions, 0.0F);
        if (after > 0) {
            for (int at = 0; at < kPositions; ++at) {
                by_position[at * width + std::clamp(at - (after - 1), 0, steps - 1)] = 1.0F;
            }
        } else {
            for (int token = 0; token < n_vocab; ++token) {
                const auto said = std::find(script.begin(), script.end() - 1, token);
                by_token[token * width + (said == script.end() - 1 ? 0 : static_cast<int>(said - script.begin()) + 1)] = 1.0F;
            }
        }
        // And what it says there.
        float* output = make("output.weight", width, n_vocab, 0.0F);
        for (int step = 0; step < steps; ++step) {
            output[script[static_cast<std::size_t>(step)] * width + step] = 1.0F;
        }
        // One layer that adds nothing.
        make("output_norm.weight", width, 0, 1.0F);
        make("output_norm.bias", width, 0, 0.0F);
        make("blk.0.attn_norm.weight", width, 0, 1.0F);
        make("blk.0.attn_norm.bias", width, 0, 0.0F);
        make("blk.0.attn_qkv.weight", width, 3 * width, 0.0F);
        make("blk.0.attn_qkv.bias", 3 * width, 0, 0.0F);
        make("blk.0.attn_output.weight", width, width, 0.0F);
        make("blk.0.attn_output.bias", width, 0, 0.0F);
        make("blk.0.ffn_norm.weight", width, 0, 1.0F);
        make("blk.0.ffn_norm.bias", width, 0, 0.0F);
        make("blk.0.ffn_up.weight", width, width, 0.0F);
        make("blk.0.ffn_up.bias", width, 0, 0.0F);
        make("blk.0.ffn_down.weight", width, width, 0.0F);
        make("blk.0.ffn_down.bias", width, 0, 0.0F);

        gguf_set_val_str(gguf, "general.architecture", "gpt2");
        gguf_set_val_u32(gguf, "gpt2.context_length", kPositions);
        gguf_set_val_u32(gguf, "gpt2.embedding_length", static_cast<std::uint32_t>(width));
        gguf_set_val_u32(gguf, "gpt2.feed_forward_length", static_cast<std::uint32_t>(width));
        gguf_set_val_u32(gguf, "gpt2.block_count", 1);
        gguf_set_val_u32(gguf, "gpt2.attention.head_count", 1);
        gguf_set_val_f32(gguf, "gpt2.attention.layer_norm_epsilon", 1e-5F);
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
        gguf_set_val_bool(gguf, "tokenizer.ggml.add_bos_token", false);
        gguf_set_val_bool(gguf, "tokenizer.ggml.add_space_prefix", false);
        if (!chat_template.empty()) {
            gguf_set_val_str(gguf, "tokenizer.chat_template", chat_template.c_str());
        }
        const bool written = gguf_write_to_file(gguf, file.string().c_str(), /*only_meta=*/false);
        gguf_free(gguf);
        ggml_free(ctx);
        if (!written) {
            std::printf("      could not write %s\n", file.string().c_str());
        }
        return written;
    }
};
