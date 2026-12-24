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
// It needs a runtime to be loaded with, so what uses it is a MODEL_TEST, which
// runs where CRUCIBLE_TEST_MODEL names a model: there is a runtime there.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <ggml.h>
#include <gguf.h>
#include <llama.h>
#include <nlohmann/json.hpp>

#include "crucible/llm/batch_chat.hpp"
#include "crucible/llm/loaded_model.hpp"
#include "crucible/llm/model_host.hpp"
#include "crucible/llm/open_chat.hpp"
#include "test_helpers.hpp"

/// Gemma 2's chat template, which has no system role, calls the assistant the
/// model and ends every turn with <end_of_turn>: the one BharatGPT carries
/// over Gemma 4's vocabulary, which has no such token. Nor has any of these
/// unless it is told to.
inline constexpr const char* kGemma2Template =
    "{{ bos_token }}{% for message in messages %}{{ '<start_of_turn>' + ('model' if message['role'] == 'assistant' "
    "else message['role']) + '\\n' + message['content'] | trim + '<end_of_turn>\\n' }}{% endfor %}"
    "{% if add_generation_prompt %}{{ '<start_of_turn>model\\n' }}{% endif %}";

struct ScriptedModel {
    /// Its reply, a token each, and then the end of the reply. "</s>" ends
    /// one before that, and what follows it is the reply to a prompt that
    /// ends in the token after it: {"No", "</s>", "<high>", "Yes"} says "Yes"
    /// to one that ends in <high> and "No" to any other. That token is one of
    /// `special` or `marks`, and `after` is left at zero.
    std::vector<std::string> says;

    /// Its chat template, or empty for none.
    std::string chat_template;

    /// Which of its tokens are special, as <|end|> is, rather than words.
    std::set<std::string> special = {};

    /// Which are read whole in a prompt, as a special token is, and shown
    /// when they are said, as a word is: Qwen's <think> and </think>.
    std::set<std::string> marks = {};

    /// Tokens it has and does not say.
    std::vector<std::string> knows = {};

    /// What it says at a place in `says`, counted from none, when it may not
    /// say what is there: its second choice, for a grammar to fall back on.
    std::map<std::size_t, std::string> instead = {};

    /// How many tokens of prompt its reply starts after. Zero for any prompt:
    /// each token of the reply is then told from the one before it, so no
    /// token can come twice, and the prompt must not end in one of them.
    int after = 0;

    /// Written to `file`. False, and said, when it could not be.
    bool write(const std::filesystem::path& file) const {
        // The vocabulary: the three every one of these has, a token for each
        // byte, which is what the prompt is read as, one for a blank, and the
        // script's own.
        std::vector<std::string>  tokens{"<unk>", "<s>", "</s>"};
        std::vector<std::int32_t> types{2, 3, 3};
        for (int byte = 0; byte < 256; ++byte) {
            char name[8];
            std::snprintf(name, sizeof(name), "<0x%02X>", byte);
            tokens.emplace_back(name);
            types.push_back(6);
        }
        std::map<std::string, int> known{{"</s>", 2}};
        const auto                 add = [&](const std::string& text) {
            if (known.emplace(text, static_cast<int>(tokens.size())).second) {
                // A space is written as the lower one eighth block.
                std::string spelled;
                for (const char c : text) {
                    spelled += c == ' ' ? std::string("\xE2\x96\x81") : std::string(1, c);
                }
                tokens.push_back(spelled);
                types.push_back(special.count(text) != 0 ? 3 : marks.count(text) != 0 ? 4 : 1);
            }
            return known[text];
        };
        add(" ");
        std::vector<int> script;
        for (const std::string& text : says) {
            script.push_back(add(text));
        }
        script.push_back(2);   // </s>
        for (const std::string& text : knows) {
            add(text);
        }
        for (const auto& [place, text] : instead) {
            add(text);
        }

        constexpr int kPositions = 4096;
        const int     steps      = static_cast<int>(script.size());
        // A step each, and rows of them on 16 bytes, which a newer llama.cpp
        // insists on for an attention head: its models' heads all are.
        const int     width      = (std::max(steps, 4) + 3) / 4 * 4;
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
        // And what it says there, far enough ahead of everything else to be
        // said at any temperature.
        float* output = make("output.weight", width, n_vocab, 0.0F);
        for (int step = 0; step < steps; ++step) {
            output[script[static_cast<std::size_t>(step)] * width + step] = 16.0F;
            if (const auto other = instead.find(static_cast<std::size_t>(step)); other != instead.end()) {
                output[known[other->second] * width + step] = 8.0F;
            }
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

/// A template that ends the prompt in the level it was told, for a scripted
/// model to answer to. It takes three, as gpt-oss does, refuses any other word, as
/// Qwen 3.8's does, and will not write a conversation with a riddle in it.
inline constexpr const char* kLevelTemplate = R"({%- set level = reasoning_effort | default('unasked') -%}
{%- if level not in ('unasked', 'low', 'medium', 'high') -%}{{- raise_exception('Unexpected reasoning effort ' ~ level) -}}{%- endif -%}
{%- for message in messages -%}
{%- if 'riddle' in message.content -%}{{- raise_exception('No riddles') -}}{%- endif -%}
{{- message.role + ': ' + message.content + '\n' -}}
{%- endfor -%}
{%- if add_generation_prompt -%}{{- '<' ~ level ~ '>' -}}{%- endif -%})";

/// A model that says which level its prompt told it.
inline ScriptedModel says_its_level() {
    ScriptedModel script;
    script.says    = {"Unasked", "</s>", "<low>", "Low", "</s>", "<medium>", "Medium", "</s>", "<high>", "High"};
    script.special = {"<low>", "<medium>", "<high>"};
    script.chat_template = kLevelTemplate;
    return script;
}

/// A model that says what it is told to, loaded, with a folder of its own.
class Scripted {
public:
    explicit Scripted(const ScriptedModel& script, int sequences = 1)
        : host_((dir_.path() / "llama.log").string()) {
        const std::filesystem::path file = dir_.path() / "scripted.gguf";
        if (!script.write(file)) {
            return;
        }
        params.model       = file.string();
        params.path        = file.string();
        params.n_ctx       = 512 * sequences;
        params.sequences   = sequences;
        params.own_caches  = sequences > 1;
        params.temperature = 0.0F;
        params.max_tokens  = 64;
        std::string error;
        model = host_.acquire_expert("scripted", params, {}, {}, error);
        CHECK(model != nullptr);
        if (model == nullptr) {
            std::printf("      %s\n", error.c_str());
        }
    }
    ~Scripted() {
        host_.release_experts();
        llama_log_set(nullptr, nullptr);
    }
    Scripted(const Scripted&)            = delete;
    Scripted& operator=(const Scripted&) = delete;

    ModelParams  params;
    LoadedModel* model = nullptr;

    /// What it answers, a piece at a time as it was handed on, asked the
    /// chat's way.
    std::vector<std::string> chatted() const {
        std::vector<std::string>       pieces;
        ChatSink                       sink;
        const std::vector<ChatMessage> messages{{"user", "The capital of France?"}};
        sink.on_text = [&pieces](std::string_view text) { pieces.emplace_back(text); };
        const ChatResult result = model->chat(ChatRequest{messages, params, ""}, sink);
        CHECK(result.error.empty());
        CHECK(!result.stats.hit_limit);
        return pieces;
    }

    /// The same through its own template.
    std::vector<std::string> opened(const std::string& schema = {}) const {
        std::vector<std::string> pieces;
        OpenChat                 asked;
        asked.messages = nlohmann::json::array({{{"role", "user"}, {"content", "The capital of France?"}}});
        asked.schema   = schema;
        asked.params   = params;
        OpenChatSink sink;
        sink.on_delta = [&pieces](const OpenChatDelta& delta) { pieces.push_back(delta.content); };
        const OpenChatResult result = model->open_chat(asked, sink);
        CHECK_EQ(result.error, std::string());
        CHECK(!result.stats.hit_limit);
        return pieces;
    }

    /// And from a batch, as the Bench asks.
    std::vector<std::string> batched() const {
        std::vector<std::string> pieces;
        ChatSink                 sink;
        sink.on_text = [&pieces](std::string_view text) { pieces.emplace_back(text); };
        BatchChat batch(*model, 2);
        CHECK(batch.chat({{"user", "The capital of France?"}}, params, sink).error.empty());
        return pieces;
    }

private:
    TempDir   dir_;
    ModelHost host_;
};

inline std::string joined(const std::vector<std::string>& pieces) {
    std::string whole;
    for (const std::string& piece : pieces) {
        whole += piece;
    }
    return whole;
}
