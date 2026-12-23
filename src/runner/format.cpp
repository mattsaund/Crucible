// SPDX-License-Identifier: MIT
#include "crucible/runner/format.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <regex>
#include <string>
#include <system_error>
#include <utility>

#include <nlohmann/json.hpp>

#include "crucible/util/gguf.hpp"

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

/// Part of a file, read as the little-endian numbers in it. Past its end all
/// of them are zero: a file says where in it to look next, and may be wrong.
class Numbers {
public:
    Numbers(std::ifstream& in, std::uint64_t from, std::uint64_t to) {
        constexpr std::uint64_t kMost = std::uint64_t{1} << 20;
        bytes_.resize(to > from && to - from <= kMost ? static_cast<std::size_t>(to - from) : 0);
        in.clear();
        in.seekg(static_cast<std::streamoff>(from));
        in.read(bytes_.data(), static_cast<std::streamsize>(bytes_.size()));
        bytes_.resize(in.gcount() > 0 ? static_cast<std::size_t>(in.gcount()) : 0);
    }

    std::uint64_t size() const { return bytes_.size(); }

    std::uint64_t at(std::uint64_t place, unsigned wide) const {
        std::uint64_t out = 0;
        for (unsigned i = wide; i-- > 0;) {
            const std::uint64_t one = place + i;
            out = out << 8 | (one < bytes_.size() ? static_cast<unsigned char>(bytes_[static_cast<std::size_t>(one)]) : 0U);
        }
        return out;
    }

    // A flat buffer: tables of fields, each found by its number through a
    // list that says how far into the table it is, and numbers that say how
    // much further on whatever they stand for begins.

    /// Field `which` of the table at `table`, 0 when it has none.
    std::uint64_t field(std::uint64_t table, unsigned which) const {
        const auto          back  = static_cast<std::int32_t>(static_cast<std::uint32_t>(at(table, 4)));
        const std::uint64_t shape = table - static_cast<std::uint64_t>(static_cast<std::int64_t>(back));
        const std::uint64_t entry = 4 + 2 * std::uint64_t{which};
        const std::uint64_t far   = entry + 2 <= at(shape, 2) ? at(shape + entry, 2) : 0;
        return far == 0 ? 0 : table + far;
    }

    std::uint64_t value(std::uint64_t table, unsigned which, unsigned wide) const {
        const std::uint64_t place = field(table, which);
        return place == 0 ? 0 : at(place, wide);
    }

    std::uint64_t follow(std::uint64_t place) const { return place + at(place, 4); }

    std::string text(std::uint64_t place, std::uint64_t length) const {
        return place < size() ? bytes_.substr(static_cast<std::size_t>(place), static_cast<std::size_t>(std::min(length, size())))
                              : std::string();
    }

    /// A protocol buffer's number: seven bits in each byte, until one that
    /// does not say there is another. `place` ends up behind it.
    std::uint64_t varint(std::uint64_t& place) const {
        std::uint64_t out = 0;
        for (unsigned shift = 0; shift < 64; shift += 7) {
            const std::uint64_t one = at(place++, 1);
            out |= (one & 127U) << shift;
            if (one < 128) {
                break;
            }
        }
        return out;
    }

private:
    std::string bytes_;
};

/// What a .litertlm file says of the model in it.
struct AboutLiteRt {
    std::uint64_t tokens = 0;      ///< the most of context it was made for
    std::string   chat_template;   ///< in Jinja, as its makers wrote it
};

/// The file begins with a flat buffer that lists its sections, and one of
/// those is about the model, a protocol buffer.
AboutLiteRt about_litert(const std::filesystem::path& file) {
    constexpr std::uint64_t kHead       = 32;   // "LITERTLM", three versions, and where the list ends
    constexpr std::uint64_t kAboutModel = 5;    // the kind of section it is
    constexpr std::uint64_t kTokens     = 5;    // the numbers its fields have there
    constexpr std::uint64_t kTemplate   = 7;
    constexpr std::uint64_t kMostParts  = 4096;
    AboutLiteRt             said;
    std::ifstream           in(file, std::ios::binary);
    std::array<char, 8>     magic{};
    if (!in.read(magic.data(), magic.size()) || std::string_view(magic.data(), magic.size()) != "LITERTLM") {
        return said;
    }
    const Numbers       start(in, 0, kHead);
    const Numbers       head(in, kHead, start.at(24, 8));
    const std::uint64_t parts = head.follow(head.field(head.follow(0), 1));
    const std::uint64_t list  = head.follow(head.field(parts, 0));
    const std::uint64_t count = std::min(head.at(list, 4), kMostParts);
    for (std::uint64_t i = 0; i < count; ++i) {
        const std::uint64_t part = head.follow(list + 4 + 4 * i);
        if (head.value(part, 3, 1) != kAboutModel) {
            continue;
        }
        const Numbers about(in, head.value(part, 1, 8), head.value(part, 2, 8));
        std::uint64_t place = 0;
        while (place < about.size()) {
            const std::uint64_t key = about.varint(place);
            switch (key & 7U) {
                case 0:
                    if (const std::uint64_t number = about.varint(place); key >> 3 == kTokens) {
                        said.tokens = number;
                    }
                    break;
                case 1: place += 8; break;
                case 2: {
                    const std::uint64_t length = about.varint(place);
                    if (key >> 3 == kTemplate) {
                        said.chat_template = about.text(place, length);
                    }
                    place = length > about.size() ? about.size() : place + length;
                    break;
                }
                case 5: place += 4; break;
                default: return said;
            }
        }
        break;
    }
    return said;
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

std::uint64_t context_limit(const std::filesystem::path& path) {
    const Format format = format_of(path);
    if (format == Format::LiteRt) {
        // The name of one can say it too, "_ekv2048". Where the two do not
        // agree the smaller is what the file holds.
        static const std::regex named(R"(ekv(\d{3,7}))", std::regex::icase);
        const std::string       name = path.filename().string();
        const std::uint64_t     said = about_litert(path).tokens;
        std::smatch             match;
        const std::uint64_t     also = std::regex_search(name, match, named) ? std::stoull(match[1].str()) : 0;
        return said == 0 || (also > 0 && also < said) ? also : said;
    }
    if (format == Format::None || format == Format::Gguf) {
        return 0;
    }
    json config = read_json(path / "config.json");
    if (!config.is_object()) {
        return 0;
    }
    // A model that also sees or hears keeps its text model's figures apart.
    if (const auto text = config.find("text_config"); text != config.end() && text->is_object()) {
        config = json(*text);
    }
    for (const char* key : {"max_position_embeddings", "n_positions", "max_seq_len", "seq_length"}) {
        if (const auto found = config.find(key); found != config.end() && found->is_number_unsigned()) {
            return found->get<std::uint64_t>();
        }
    }
    return 0;
}

std::string chat_template(const std::filesystem::path& path) {
    std::error_code ec;
    if (std::filesystem::is_directory(path, ec)) {
        if (std::ifstream jinja(path / "chat_template.jinja", std::ios::binary); jinja) {
            return std::string(std::istreambuf_iterator<char>(jinja), std::istreambuf_iterator<char>());
        }
        const json config = read_json(path / "tokenizer_config.json");
        const auto found  = config.is_object() ? config.find("chat_template") : config.end();
        if (!config.is_object() || found == config.end()) {
            return {};
        }
        if (found->is_string()) {
            return found->get<std::string>();
        }
        // A list of named templates, of which "default" is the chat's.
        if (found->is_array()) {
            for (const json& one : *found) {
                if (one.is_object() && one.value("name", std::string()) == "default") {
                    return one.value("template", std::string());
                }
            }
        }
        return {};
    }
    if (format_of(path) == Format::LiteRt) {
        return about_litert(path).chat_template;
    }
    const std::optional<gguf::File> header = gguf::File::read(path);
    return header ? header->text("tokenizer.chat_template") : std::string();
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
