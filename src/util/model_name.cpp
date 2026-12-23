// SPDX-License-Identifier: MIT
//
// See model_name.hpp.
#include "crucible/util/model_name.hpp"

#include <algorithm>
#include <cctype>
#include <iterator>
#include <regex>

#include "crucible/util/format.hpp"

namespace crucible::model_name {
namespace {

/// `name` in lower case, and without a ".gguf" at its end.
std::string stem_of(std::string_view name) {
    std::string stem = format::to_lower(std::string(name));
    if (stem.size() > 5 && stem.compare(stem.size() - 5, 5, ".gguf") == 0) {
        stem.resize(stem.size() - 5);
    }
    return stem;
}

/// A quantization of llama.cpp's, at a boundary on both sides, so the "Q4" of
/// "Qwen" and the "F16" of "BF16" are not read as quantizations of their own.
const std::regex& gguf_quant() {
    static const std::regex quant(
        R"((?:^|[-_./])((?:ud-)?(?:iq[1-4]_(?:xxs|xs|nl|s|m|l)|q[2-8]_k(?:_[a-z]{1,3})?|)"
        R"(q4_0_4_[48]|q4_0_8_8|q[2-8]_[01]|tq[12]_0|mxfp4(?:_moe)?|bf16|f16|f32|fp16|fp8))(?=$|[-_.]))");
    return quant;
}

}  // namespace

std::string quant_of(std::string_view name) {
    static const std::regex bits(R"((?:^|[-_./])(\d{1,2})[-_]?bits?(?=$|[-_.]))");
    static const std::regex named(R"((?:^|[-_./])(mxfp4|nvfp4|dwq|bf16|fp16|fp8)(?=$|[-_.]))");

    const std::string stem = stem_of(name);
    std::smatch       match;
    if (std::regex_search(stem, match, gguf_quant())) {
        std::string quant = match[1].str();
        std::transform(quant.begin(), quant.end(), quant.begin(),
                       [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
        return quant;
    }
    if (std::regex_search(stem, match, bits)) {
        return match[1].str() + "bit";
    }
    if (std::regex_search(stem, match, named)) {
        return match[1].str();
    }
    return {};
}

std::string base_of(std::string_view file) {
    static const std::regex shard(R"(-\d{5}-of-\d{5}$)");
    std::string             stem = std::regex_replace(stem_of(file), shard, "");
    // The last one in the name, when there are two: "gemma-4-bf16-Q4_K_M".
    std::smatch last;
    for (std::sregex_iterator at(stem.begin(), stem.end(), gguf_quant()), end; at != end; ++at) {
        last = *at;
    }
    if (!last.empty()) {
        stem.erase(static_cast<std::size_t>(last.position()), static_cast<std::size_t>(last.length()));
    }
    if (const std::size_t at = stem.find("mmproj"); at != std::string::npos) {
        stem.erase(at, 6);
    }
    // What stood between the parts taken out: one separator, and none at the ends.
    const auto  separates = [](char c) { return c == '-' || c == '_' || c == '.'; };
    std::string base;
    for (const char c : stem) {
        if (separates(c) && (base.empty() || separates(base.back()))) {
            continue;
        }
        base += c;
    }
    while (!base.empty() && separates(base.back())) {
        base.pop_back();
    }
    return base == "model" ? std::string() : base;
}

}  // namespace crucible::model_name
