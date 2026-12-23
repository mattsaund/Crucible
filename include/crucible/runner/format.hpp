// SPDX-License-Identifier: MIT
//
// What kind of model a path is.
//
// GGUF is one file. The rest are mostly folders, told apart by what is in
// them: a Hugging Face download, the same quantized for ExLlama, one converted
// for MLX, one exported for ONNX Runtime or for OpenVINO. Which runtime can
// run a model follows from this and nothing else, so it is read from the
// files themselves and never guessed from a name.
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace crucible::runner {

enum class Format {
    None,         ///< not a model this program knows
    Gguf,         ///< llama.cpp's: one .gguf file
    Mlx,          ///< Apple's MLX: a folder, its weights written by MLX
    Safetensors,  ///< as published on Hugging Face: a folder of .safetensors
    Exl3,         ///< the same, quantized for ExLlamaV3
    Onnx,         ///< exported for ONNX Runtime: a folder with a genai_config.json
    OpenVino,     ///< exported for OpenVINO: a folder with an openvino_model.xml
    LiteRt,       ///< Google's LiteRT-LM: one .litertlm file
};

/// "gguf", "mlx": what the config, the API and the page call it.
std::string_view format_id(Format format);
Format           format_from_id(std::string_view id);

/// What it is called on screen: "GGUF", "Safetensors".
std::string_view format_name(Format format);

/// Every format, in the order they are listed.
const std::vector<Format>& formats();

/// What the model at `path` is. Looks into a folder's config.json and the
/// head of its first weights, and remembers the answer until the folder
/// changes: the models list asks about every folder each time it is drawn.
Format format_of(const std::filesystem::path& path);

/// How its weights were rounded off, as the folder's config.json calls it:
/// "awq", "gptq", "fp8". Empty for one that was not, and for a file. A
/// runtime reads some of them and not others.
std::string quant_method(const std::filesystem::path& path);

/// What that is called on screen: "AWQ", "FP8", "bitsandbytes".
std::string quant_name(std::string_view method);

/// The most tokens of context the model at `path` was made for, by what its
/// config.json or its file says, and 0 when that is nothing. 0 as well for a
/// GGUF, which whatever runs it reads itself.
std::uint64_t context_limit(const std::filesystem::path& path);

/// The chat template the model at `path` was made with, in Jinja: a GGUF's
/// own, a LiteRT file's, or a folder's, which is in chat_template.jinja or in
/// tokenizer_config.json. Empty when it has none to read.
std::string chat_template(const std::filesystem::path& path);

/// The size of its weights, a file's or everything in a folder that holds
/// them. Zero when it cannot be read.
std::uintmax_t model_bytes(const std::filesystem::path& path);

}  // namespace crucible::runner
