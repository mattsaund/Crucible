// SPDX-License-Identifier: MIT
//
// MLX models: the format Apple Silicon runs natively, and the one LM Studio
// and the mlx-community uploads on Hugging Face use for it.
//
// An MLX model is not a file but a folder -- a config.json and the weights as
// .safetensors -- and llama.cpp cannot read one. MLX can: mlx-lm, which the
// training environment already has on a Mac because the fine-tuner there is
// MLX, comes with a server that speaks the chat-completions API. So an MLX
// model is answered by that server, one of the runtimes in runner/catalog.hpp.
#pragma once

#include <filesystem>
#include <string>

namespace crucible::mlx {

/// Whether `path` is a folder holding a model MLX can run: one written by MLX,
/// or as published on Hugging Face, a config.json and the weights as one or
/// more .safetensors files.
bool is_model_dir(const std::filesystem::path& path);

/// Empty when this machine can run an MLX model; why it cannot otherwise.
/// Asks Crucible's Python whether it has mlx-lm, and remembers the answer
/// for a minute -- the models list asks every time it is drawn.
std::string unavailable();

}  // namespace crucible::mlx
