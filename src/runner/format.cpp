// SPDX-License-Identifier: MIT
#include "crucible/runner/format.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <system_error>
#include <utility>

#include <nlohmann/json.hpp>

namespace crucible::runner {
namespace {

using json = nlohmann::json;

struct Named {
    Format           format;
    std::string_view id;
    std::string_view name;
};

constexpr std::array kNames{
    Named{Format::Gguf, "gguf", "GGUF"},
    Named{Format::Mlx, "mlx", "MLX"},
    Named{Format::Safetensors, "safetensors", "Safetensors"},
    Named{Format::Exl3, "exl3", "EXL3"},
    Named{Format::Onnx, "onnx", "ONNX"},
    Named{Format::OpenVino, "openvino", "OpenVINO"},
    Named{Format::LiteRt, "litert", "LiteRT"},
};

std::string lowered(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

json read_json(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    return in ? json::parse(in, nullptr, /*allow_exceptions=*/false) : json();
}

/// Who wrote a .safetensors file, by the "format" in its header: "pt" for
/// PyTorch's, "mlx" for MLX's. The header is JSON behind its length, with the
/// tensors listed after what is wanted here, or before it.
std::string weights_written_by(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    std::array<unsigned char, 8> raw{};
    if (!in.read(reinterpret_cast<char*>(raw.data()), raw.size())) {
        return {};
    }
    std::uint64_t length = 0;
    for (std::size_t i = raw.size(); i-- > 0;) {
        length = length << 8 | raw[i];
    }
    // A header is a hundred bytes a tensor. Anything past this is a file
    // that is not what it says.
    constexpr std::uint64_t kMost = std::uint64_t{64} << 20;
    if (length < 2 || length > kMost) {
        return {};
    }
    std::string head(static_cast<std::size_t>(length), '\0');
    if (!in.read(head.data(), static_cast<std::streamsize>(head.size()))) {
        return {};
    }
    const json parsed = json::parse(head, nullptr, /*allow_exceptions=*/false);
    if (!parsed.is_object()) {
        return {};
    }
    const auto about = parsed.find("__metadata__");
    return about != parsed.end() && about->is_object() ? about->value("format", std::string()) : std::string();
}

/// What a folder was found to be.
struct Looked {
    Format      format = Format::None;
    std::string method;   ///< see quant_method
};

Looked look_into(const std::filesystem::path& folder) {
    std::error_code ec;
    const auto has = [&](const char* name) { return std::filesystem::is_regular_file(folder / name, ec); };
    if (has("genai_config.json")) {
        return {Format::Onnx, {}};
    }
    if (has("openvino_model.xml") || has("openvino_language_model.xml")) {
        return {Format::OpenVino, {}};
    }
    if (!has("config.json")) {
        return {};
    }
    std::filesystem::path weights;
    for (std::filesystem::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().extension() == ".safetensors" && (weights.empty() || it->path() < weights)) {
            weights = it->path();
        }
    }
    if (weights.empty()) {
        return {};
    }
    std::string how_rounded;
    const json  config = read_json(folder / "config.json");
    if (config.is_object()) {
        if (const auto how = config.find("quantization_config"); how != config.end() && how->is_object()) {
            const auto method = how->find("quant_method");
            if (method != how->end() && method->is_string()) {
                how_rounded = lowered(method->get<std::string>());
            }
            if (how_rounded == "exl3") {
                return {Format::Exl3, how_rounded};
            }
        }
        // MLX's converter writes what it did under a key of its own, with or
        // without the one everybody else uses beside it.
        if (const auto how = config.find("quantization"); how != config.end() && how->is_object()
            && how->contains("group_size")) {
            return {Format::Mlx, {}};
        }
    }
    return weights_written_by(weights) == "mlx" ? Looked{Format::Mlx, {}} : Looked{Format::Safetensors, how_rounded};
}

/// What is at `path`. Remembered until the folder changes.
Looked look_at(const std::filesystem::path& path) {
    std::error_code ec;
    const std::filesystem::file_status status = std::filesystem::status(path, ec);
    if (ec) {
        return {};
    }
    if (std::filesystem::is_regular_file(status)) {
        const std::string extension = lowered(path.extension().string());
        return {extension == ".gguf" ? Format::Gguf : extension == ".litertlm" ? Format::LiteRt : Format::None, {}};
    }
    if (!std::filesystem::is_directory(status)) {
        return {};
    }
    // By the folder's own time, which moves when a file in it comes or goes:
    // a download still under way is looked at again once the rest is there.
    static std::mutex mutex;
    static std::map<std::string, std::pair<std::filesystem::file_time_type, Looked>> known;
    const std::filesystem::file_time_type stamp = std::filesystem::last_write_time(path, ec);
    const std::string                     key   = path.string();
    {
        const std::lock_guard<std::mutex> lock(mutex);
        if (const auto found = known.find(key); !ec && found != known.end() && found->second.first == stamp) {
            return found->second.second;
        }
    }
    Looked looked = look_into(path);
    if (!ec) {
        const std::lock_guard<std::mutex> lock(mutex);
        if (known.size() > 4096) {
            known.clear();
        }
        known[key] = {stamp, looked};
    }
    return looked;
}

}  // namespace

std::string_view format_id(Format format) {
    for (const Named& one : kNames) {
        if (one.format == format) {
            return one.id;
        }
    }
    return {};
}

Format format_from_id(std::string_view id) {
    for (const Named& one : kNames) {
        if (one.id == id) {
            return one.format;
        }
    }
    return Format::None;
}

std::string_view format_name(Format format) {
    for (const Named& one : kNames) {
        if (one.format == format) {
            return one.name;
        }
    }
    return {};
}

const std::vector<Format>& formats() {
    static const std::vector<Format> all = [] {
        std::vector<Format> out;
        for (const Named& one : kNames) {
            out.push_back(one.format);
        }
        return out;
    }();
    return all;
}

Format format_of(const std::filesystem::path& path) { return look_at(path).format; }

std::string quant_method(const std::filesystem::path& path) { return look_at(path).method; }

std::string quant_name(std::string_view method) {
    std::string name(method);
    // The initials are written as such, the names of programs as they are.
    if (name != "bitsandbytes" && name != "compressed-tensors") {
        std::transform(name.begin(), name.end(), name.begin(),
                       [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    }
    return name;
}

std::uintmax_t model_bytes(const std::filesystem::path& path) {
    std::error_code ec;
    if (std::filesystem::is_regular_file(path, ec)) {
        const std::uintmax_t size = std::filesystem::file_size(path, ec);
        return ec ? 0 : size;
    }
    std::uintmax_t total = 0;
    for (std::filesystem::directory_iterator it(path, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code   each;
        const std::string name = it->path().filename().string();
        const std::string end_ = lowered(it->path().extension().string());
        // The weights of any of the formats: ONNX keeps them in a .data file
        // beside its graph, OpenVINO in a .bin beside its .xml.
        if (end_ == ".safetensors" || end_ == ".onnx" || end_ == ".data" || end_ == ".bin"
            || name.find(".onnx_data") != std::string::npos) {
            const std::uintmax_t size = it->is_regular_file(each) ? it->file_size(each) : 0;
            total += each ? 0 : size;
        }
    }
    return total;
}

}  // namespace crucible::runner
