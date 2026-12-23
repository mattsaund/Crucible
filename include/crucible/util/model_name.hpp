// SPDX-License-Identifier: MIT
//
// What a model's file name says: which model it is, and how it was quantized.
#pragma once

#include <string>
#include <string_view>

namespace crucible::model_name {

/// The quantization a file or repository is named for: "Q4_K_M", "UD-Q4_K_XL",
/// "BF16", "4bit". Empty when its name says none.
std::string quant_of(std::string_view name);

/// Which model a GGUF is of: its name in lower case, without the
/// quantization, the number of a shard, and the "mmproj" of a projector. The
/// quantizations of one model and its projector have the same one. Empty for a
/// name that says nothing else, as "mmproj-model-f16.gguf" does.
std::string base_of(std::string_view file);

}  // namespace crucible::model_name
