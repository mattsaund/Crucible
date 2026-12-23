// SPDX-License-Identifier: MIT
//
// See hub.hpp.
#include "crucible/market/hub.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cctype>
#include <cstdio>
#include <future>
#include <map>
#include <regex>

#include <nlohmann/json.hpp>

#include "crucible/lab/hub.hpp"
#include "crucible/runtime/devices.hpp"
#include "crucible/util/format.hpp"
#include "crucible/util/http.hpp"
#include "crucible/util/resources.hpp"

namespace crucible::market {
namespace {

using json = nlohmann::json;

constexpr const char* kSite = "https://huggingface.co/";
constexpr std::uint64_t kGiB = 1ULL << 30;

/// Percent-encode a query or a path segment.
std::string encode(std::string_view text) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(text.size() * 3);
    for (const char raw : text) {
        const auto c = static_cast<unsigned char>(raw);
        if (std::isalnum(c) != 0 || c == '-' || c == '_' || c == '.' || c == '~') {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += kHex[c >> 4];
            out += kHex[c & 0x0F];
        }
    }
    return out;
}

/// A number wherever the hub put one, and nothing where it did not.
std::uint64_t number(const json& node, const char* key) {
    const auto found = node.find(key);
    if (found == node.end()) {
        return 0;
    }
    if (found->is_number_unsigned()) { return found->get<std::uint64_t>(); }
    if (found->is_number_integer())  { return static_cast<std::uint64_t>(std::max<std::int64_t>(0, found->get<std::int64_t>())); }
    if (found->is_number_float())    { return static_cast<std::uint64_t>(std::max(0.0, found->get<double>())); }
    return 0;
}

std::string text(const json& node, const char* key) {
    const auto found = node.find(key);
    return found != node.end() && found->is_string() ? found->get<std::string>() : std::string();
}

std::string lower(std::string_view text) { return format::to_lower(std::string(text)); }

bool contains(std::string_view haystack, std::string_view needle) {
    return haystack.find(needle) != std::string_view::npos;
}

/// One repository out of whatever the hub sent about it, from a search or
/// from its own page: the two carry the same fields where they overlap.
Listing listing_of(const json& node) {
    Listing listing;
    listing.id = text(node, "id");
    if (listing.id.empty()) {
        listing.id = text(node, "modelId");
    }
    if (const std::size_t slash = listing.id.find('/'); slash != std::string::npos) {
        listing.author = listing.id.substr(0, slash);
        listing.name   = listing.id.substr(slash + 1);
    } else {
        listing.name = listing.id;
    }
    listing.downloads = number(node, "downloads");
    listing.likes     = number(node, "likes");
    listing.trending  = number(node, "trendingScore");
    listing.updated   = text(node, "lastModified");
    listing.pipeline  = text(node, "pipeline_tag");

    // "gated" is false, "auto" or "manual": anything but false needs a
    // browser and an accepted license before a download will work.
    if (const auto gated = node.find("gated"); gated != node.end()) {
        listing.gated = gated->is_boolean() ? gated->get<bool>() : !gated->is_null();
    }

    std::vector<std::string> tags;
    std::string              tagged_base;
    if (const auto found = node.find("tags"); found != node.end() && found->is_array()) {
        for (const json& tag : *found) {
            if (!tag.is_string()) {
                continue;
            }
            const std::string& raw = tag.get_ref<const std::string&>();
            // What it was made from: the card's base_model, which the hub
            // repeats as a tag, "base_model:Qwen/Qwen3-8B", and again with how,
            // "base_model:quantized:Qwen/Qwen3-8B". It does so only for a
            // repository it knows, in its own capitals, so the first such tag
            // is believed before the card.
            if (tagged_base.empty() && raw.rfind("base_model:", 0) == 0 && raw.find(':', 11) == std::string::npos) {
                tagged_base = raw.substr(11);
            }
            tags.push_back(lower(raw));
        }
    }
    const auto tagged = [&tags](std::initializer_list<std::string_view> wanted) {
        return std::any_of(tags.begin(), tags.end(), [&wanted](const std::string& tag) {
            return std::find(wanted.begin(), wanted.end(), tag) != wanted.end();
        });
    };
    for (const std::string& tag : tags) {
        if (tag.rfind("license:", 0) == 0) {
            listing.license = tag.substr(8);
        }
    }
    listing.base_model = tagged_base;
    if (const auto card = node.find("cardData"); card != node.end() && card->is_object()) {
        if (listing.license.empty()) {
            listing.license = text(*card, "license");
        }
        // No such tag when the card names a repository the hub does not know,
        // in other capitals say: then the card's own word, the first of a
        // merge's several.
        if (const auto base = card->find("base_model"); base != card->end() && listing.base_model.empty()) {
            if (base->is_string()) {
                listing.base_model = base->get<std::string>();
            } else if (base->is_array() && !base->empty() && base->front().is_string()) {
                listing.base_model = base->front().get<std::string>();
            }
        }
        // A picture of its own, which the Models tab shows as its logo.
        listing.thumbnail = text(*card, "thumbnail");
    }

    // How big it is: the weights' own count when the hub read one, then the
    // name -- "Llama-3.2-1B" -- which is most of what a quantized copy has.
    std::string chat_template;
    if (const auto gguf = node.find("gguf"); gguf != node.end() && gguf->is_object()) {
        listing.params_b     = static_cast<double>(number(*gguf, "total")) / 1e9;
        listing.architecture = text(*gguf, "architecture");
        listing.context      = number(*gguf, "context_length");
        chat_template        = lower(text(*gguf, "chat_template"));
    }
    bool packed = false;
    if (listing.params_b <= 0.0) {
        if (const auto weights = node.find("safetensors"); weights != node.end() && weights->is_object()) {
            listing.params_b = static_cast<double>(number(*weights, "total")) / 1e9;
            // Rounded off to four bits, two of them and more are kept in one
            // number, and it is the numbers the hub counts.
            std::uint64_t whole = 0;
            if (const auto kinds = weights->find("parameters"); kinds != weights->end() && kinds->is_object()) {
                for (const auto& [kind, count] : kinds->items()) {
                    whole += !kind.empty() && (kind.front() == 'U' || kind.front() == 'I') ? number(*kinds, kind.c_str()) : 0;
                }
            }
            packed = whole > number(*weights, "total") / 4;
        }
    }
    if (const auto config = node.find("config"); config != node.end() && config->is_object()) {
        if (listing.architecture.empty()) {
            listing.architecture = text(*config, "model_type");
        }
        if (chat_template.empty()) {
            chat_template = lower(text(*config, "chat_template_jinja"));
        }
        if (const auto words = config->find("tokenizer_config");
            chat_template.empty() && words != config->end() && words->is_object()) {
            chat_template = lower(text(*words, "chat_template"));
        }
    }
    // The hub counts one file of the repository, which can be its draft head
    // or its projector: a name that says "27B" is believed over a count far
    // from it.
    const double named_b = lab::hub::parameters_from_name(listing.name);
    if (listing.params_b <= 0.0
        || (named_b > 0.0 && (packed || listing.params_b > named_b * 2 || listing.params_b < named_b / 2))) {
        listing.params_b = named_b > 0.0 ? named_b : listing.params_b;
    }

    // What it can do, the way LM Studio tells: from what it is tagged with,
    // and from its chat template, which has a place for tool calls when it
    // takes them and for thinking when it thinks.
    const std::string pipeline = lower(listing.pipeline);
    listing.vision = pipeline == "image-text-to-text" || pipeline == "image-to-text"
                  || pipeline == "visual-question-answering" || pipeline == "any-to-any"
                  || tagged({"vision", "multimodal", "image-text-to-text"});
    listing.tools = tagged({"tool-use", "tool_use", "function-calling", "tools", "agent"})
                 || (contains(chat_template, "tools")
                     && (contains(chat_template, "tool_call") || contains(chat_template, "function")));
    listing.reasoning = tagged({"reasoning", "thinking"})
                     || contains(chat_template, "<think>") || contains(chat_template, "enable_thinking")
                     || contains(chat_template, "reasoning_content")
                     || contains(chat_template, "<|channel|>analysis");
    return listing;
}

bool get(const std::string& url, util::http::Response& response, std::string& error) {
    util::http::Request request;
    request.url             = url;
    request.headers         = {{"Accept", "application/json"}};
    request.timeout_seconds = 20;
    response = util::http::send(request);
    if (!response.ok()) {
        error = "Hugging Face could not be reached (" + response.reason() + ")";
        return false;
    }
    return true;
}

/// "Qwen3.8-27B-MLX-4bit" is "Qwen3.8-27B-MLX" in another number of bits:
/// the name, without the quantization it ends in. Empty when it ends in none.
std::string without_quant(std::string_view name) {
    const std::string quant = quant_of(name);
    if (quant.empty()) {
        return {};
    }
    const std::string lowered = lower(name);
    const std::size_t at      = lowered.rfind(lower(quant));
    if (at == std::string::npos || at == 0) {
        return {};
    }
    std::string base(name.substr(0, at));
    while (!base.empty() && (base.back() == '-' || base.back() == '_' || base.back() == '.')) {
        base.pop_back();
    }
    return base;
}

/// "Qwen3-0.6B" of "Qwen/Qwen3-0.6B".
std::string_view name_in(std::string_view repo) { return repo.substr(repo.find('/') + 1); }

/// The words of a name, in lower case: "gemma", "3", "1b", "it", "sm8750".
std::vector<std::string> words_in(std::string_view name) {
    std::vector<std::string> words(1);
    for (const char c : lower(name)) {
        if (c == '-' || c == '_' || c == '.' || c == ' ') {
            words.emplace_back();
        } else {
            words.back() += c;
        }
    }
    words.erase(std::remove(words.begin(), words.end(), std::string()), words.end());
    return words;
}

/// Whether a LiteRT model is one to talk to on a computer, by its name. The
/// others are for a browser, for one telephone's chip, for a processor's own
/// for such work, or answer in something other than words.
bool for_a_chat(std::string_view name) {
    static constexpr std::array<std::string_view, 17> kOthers{
        "web", "npu", "aot", "tensor", "qualcomm", "intel", "mediatek", "samsung", "exynos", "coreai", "uncompiled",
        "whisper", "moonshine", "parakeet", "asr", "tts", "gguf"};
    static const std::regex chip(R"((?:sm|mt|qcs)\d{4})");
    const std::vector<std::string> words = words_in(name);
    return std::none_of(words.begin(), words.end(), [](const std::string& word) {
        return std::find(kOthers.begin(), kOthers.end(), word) != kOthers.end() || word.rfind("embedding", 0) == 0
            || std::regex_match(word, chip);
    });
}

/// Every file a repository's page lists, with its size and, for one kept in
/// LFS, its digest.
std::vector<File> files_of(const json& page) {
    std::vector<File> files;
    const auto siblings = page.find("siblings");
    if (siblings == page.end() || !siblings->is_array()) {
        return files;
    }
    for (const json& one : *siblings) {
        if (!one.is_object()) {
            continue;
        }
        File file;
        file.path = text(one, "rfilename");
        file.bytes = number(one, "size");
        // A file kept in LFS has its real size in the LFS record too.
        if (const auto lfs = one.find("lfs"); lfs != one.end() && lfs->is_object()) {
            if (const std::uint64_t real = number(*lfs, "size"); real > 0) {
                file.bytes = real;
            }
            const std::string digest = lower(text(*lfs, "sha256"));
            if (digest.size() == 64 && digest.find_first_not_of("0123456789abcdef") == std::string::npos) {
                file.sha256 = digest;
            }
        }
        if (!file.path.empty()) {
            files.push_back(std::move(file));
        }
    }
    return files;
}

/// Whether what the hub gave for `format` is a model in it. MLX's and EXL3's
/// are Safetensors files as well, a repository of GGUFs can have some left in
/// it, and an adapter is no model without the one it goes on.
bool is_in(const json& node, Format format) {
    // Of these two a search says what files there are, and much of what it
    // finds holds none to run.
    const std::string id = text(node, "id");
    if (format == Format::OpenVino) {
        return !node.contains("siblings") || !openvino_option(id, files_of(node)).files.empty();
    }
    if (format == Format::LiteRt) {
        const std::string does = lower(text(node, "pipeline_tag"));
        return does != "feature-extraction" && does != "sentence-similarity" && does != "automatic-speech-recognition"
            && does != "text-to-speech" && for_a_chat(name_in(id))
            && (!node.contains("siblings") || !litert_options(id, files_of(node)).empty());
    }
    if (format != Format::Safetensors && format != Format::Exl3) {
        return true;
    }
    const auto tags = node.find("tags");
    if (tags == node.end() || !tags->is_array()) {
        return true;
    }
    return std::none_of(tags->begin(), tags->end(), [format](const json& each) {
        const std::string tag = each.is_string() ? lower(each.get_ref<const std::string&>()) : std::string();
        return tag == "gguf" || tag == "mlx" || tag == "exl2" || tag == "peft"
            || tag.rfind("base_model:adapter:", 0) == 0 || (tag == "exl3" && format == Format::Safetensors);
    });
}

/// How a page says the repository's weights were rounded off, in lower case:
/// "exl3", "awq", or empty.
std::string quant_method(const json& page) {
    const auto config = page.find("config");
    if (config == page.end() || !config->is_object()) {
        return {};
    }
    const auto how = config->find("quantization_config");
    return how != config->end() && how->is_object() ? lower(text(*how, "quant_method")) : std::string();
}

/// What to call a repository of weights whose name does not say what they are
/// in: how they were rounded off, "MXFP4", or else what most of them are
/// written as, "BF16".
std::string written_in(const json& page) {
    if (const std::string method = quant_method(page); !method.empty() && method != "compressed-tensors") {
        std::string name = method;
        std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
        return name;
    }
    std::string   most;
    std::uint64_t count = 0;
    if (const auto weights = page.find("safetensors"); weights != page.end() && weights->is_object()) {
        if (const auto kinds = weights->find("parameters"); kinds != weights->end() && kinds->is_object()) {
            for (const auto& [kind, ignored] : kinds->items()) {
                if (const std::uint64_t here = number(*kinds, kind.c_str()); here > count) {
                    count = here;
                    most  = kind;
                }
            }
        }
    }
    return most.empty() ? "default" : most;
}

/// "Qwen3-32B-6.5bpw-h8-exl3" is at "6.5bpw-h8": an EXL3 name's bits for each
/// weight. "main" for one that does not say.
std::string bits_each(std::string_view name) {
    static const std::regex bits(R"((?:^|[-_.])(\d{1,2}(?:\.\d{1,2})?bpw(?:[-_]h\d+)?)(?=$|[-_.]))", std::regex::icase);
    const std::string whole(name);
    std::smatch       match;
    return std::regex_search(whole, match, bits) ? match[1].str() : "main";
}

/// Pages of the hub asked for all at once, each as it came, and empty where
/// it did not. What a model comes in is a page for each, and ten of those one
/// after the other are a wait.
std::vector<std::string> pages(const std::vector<std::string>& urls) {
    std::vector<std::future<std::string>> asked;
    asked.reserve(urls.size());
    for (const std::string& url : urls) {
        asked.push_back(std::async(std::launch::async, [url] {
            util::http::Response response;
            std::string          ignored;
            return get(url, response, ignored) ? response.body : std::string();
        }));
    }
    std::vector<std::string> out;
    out.reserve(urls.size());
    for (std::future<std::string>& one : asked) {
        out.push_back(one.get());
    }
    return out;
}

/// What the hub is asked for. Safetensors is how nearly everything on it is
/// kept, voices and pictures too, so for that one it is also asked for what
/// it says vLLM serves: the models that answer in words. OpenVINO's are those
/// with a chat template among them.
std::string_view filter_of(Format format) {
    switch (format) {
        case Format::Mlx:         return "filter=mlx";
        case Format::Safetensors: return "filter=safetensors&apps=vllm";
        case Format::Exl3:        return "filter=exl3";
        case Format::LiteRt:      return "filter=litert-lm";
        case Format::OpenVino:    return "filter=openvino,conversational";
        default:                  return "filter=gguf";
    }
}

/// The format a search's URL asks for: the hub writes the next page's.
Format format_in(std::string_view url) {
    for (const Format format : formats()) {
        if (contains(url, "filter=" + std::string(format_id(format)))) {
            return format;
        }
    }
    return Format::Gguf;
}

/// A path inside a repository with nothing in it that leaves a folder.
bool safe_relative(std::string_view path) {
    if (path.empty() || path.front() == '/' || path.front() == '\\' || contains(path, ":")) {
        return false;
    }
    for (const auto& part : std::filesystem::path(std::string(path))) {
        if (part == ".." || part == ".") {
            return false;
        }
    }
    return true;
}

}  // namespace

const std::vector<Format>& formats() {
    static const std::vector<Format> all{Format::Gguf, Format::Mlx,    Format::Safetensors,
                                         Format::Exl3, Format::LiteRt, Format::OpenVino};
    return all;
}

Format format_from_id(std::string_view id) {
    const Format named = runner::format_from_id(id);
    return std::find(formats().begin(), formats().end(), named) != formats().end() ? named : Format::Gguf;
}

std::string_view sort_id(Sort sort) {
    switch (sort) {
        case Sort::Downloads: return "downloads";
        case Sort::Likes:     return "likes";
        case Sort::Updated:   return "updated";
        case Sort::Best:      break;
    }
    return "best";
}

Sort sort_from_id(std::string_view id) {
    if (id == "downloads") { return Sort::Downloads; }
    if (id == "likes")     { return Sort::Likes; }
    if (id == "updated")   { return Sort::Updated; }
    return Sort::Best;
}

std::string search_url(std::string_view query, Format format, Sort sort, int limit) {
    std::string url = std::string(kSite) + "api/models?" + std::string(filter_of(format))
                    + "&limit=" + std::to_string(std::clamp(limit, 1, 100));
    if (!query.empty()) {
        url += "&search=" + encode(query);
    }
    // No sort is the hub's own order -- what is in use now -- which is what a
    // search box means by "best match". The rest are what they say.
    switch (sort) {
        case Sort::Downloads: url += "&sort=downloads&direction=-1"; break;
        case Sort::Likes:     url += "&sort=likes&direction=-1"; break;
        case Sort::Updated:   url += "&sort=lastModified&direction=-1"; break;
        case Sort::Best:      break;
    }
    // Asked for by name: expanding replaces the default fields rather than
    // adding to them, so everything read in listing_of is named here.
    for (const char* field : {"downloads", "likes", "trendingScore", "lastModified", "gguf", "safetensors",
                              "pipeline_tag", "tags", "gated", "cardData"}) {
        url += std::string("&expand%5B%5D=") + field;
    }
    if (format == Format::LiteRt || format == Format::OpenVino) {
        url += "&expand%5B%5D=siblings";   // its files, by name: see is_in
    }
    return url;
}

void rank_best(std::vector<Listing>& listings) {
    // A few points of "trending" are a handful of downloads this week; ten
    // times the downloads, or the likes, count for as much.
    const auto score = [](const Listing& l) {
        return static_cast<double>(l.trending) + 2.0 * std::log10(1.0 + static_cast<double>(l.downloads))
             + 3.0 * std::log10(1.0 + static_cast<double>(l.likes));
    };
    std::stable_sort(listings.begin(), listings.end(),
                     [&score](const Listing& a, const Listing& b) { return score(a) > score(b); });
}

std::string next_from_link(std::string_view link) {
    // <https://huggingface.co/api/models?...&cursor=...>; rel="next"
    std::size_t at = 0;
    while (at < link.size()) {
        const std::size_t open  = link.find('<', at);
        const std::size_t close = open == std::string_view::npos ? open : link.find('>', open);
        if (close == std::string_view::npos) {
            break;
        }
        const std::size_t end = link.find(',', close);
        const std::string_view params = link.substr(close + 1, end == std::string_view::npos
                                                                   ? std::string_view::npos : end - close - 1);
        if (contains(params, "rel=\"next\"") || contains(params, "rel=next")) {
            return std::string(link.substr(open + 1, close - open - 1));
        }
        at = end == std::string_view::npos ? link.size() : end + 1;
    }
    return {};
}

Page parse_search(std::string_view json_text, std::string_view link_header, Format format) {
    Page page;
    const json parsed = json::parse(json_text, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_array()) {
        return page;
    }
    for (const json& node : parsed) {
        if (!node.is_object() || !is_in(node, format)) {
            continue;
        }
        Listing listing = listing_of(node);
        if (!listing.id.empty()) {
            page.listings.push_back(std::move(listing));
        }
    }
    page.next = next_from_link(link_header);
    return page;
}

bool search(const std::string& url, Page& out, std::string& error) {
    // Only ever a URL of the hub's: a Page::next comes back from the page,
    // and the window is not a way to fetch anything else.
    if (url.rfind(std::string(kSite) + "api/models?", 0) != 0) {
        error = "not a Hugging Face search";
        return false;
    }
    util::http::Response response;
    if (!get(url, response, error)) {
        return false;
    }
    out = parse_search(response.body, response.header("link"), format_in(url));
    return true;
}

namespace {

/// A draft head by its name: "x-FastMTP-32K.gguf", "x-draft.gguf". A model
/// built with MTP layers says so too, but it also says its quantization.
bool draft_head(const std::string& low_leaf) {
    std::string word;
    for (std::size_t i = 0; i <= low_leaf.size(); ++i) {
        const char c = i < low_leaf.size() ? low_leaf[i] : '-';
        if (c != '-' && c != '_' && c != '.') {
            word += c;
            continue;
        }
        const bool head = word == "draft" || word == "drafter" || word.rfind("eagle", 0) == 0
                       || (word.size() >= 3 && word.compare(word.size() - 3, 3, "mtp") == 0);
        if (head) {
            return quant_of(low_leaf).empty();
        }
        word.clear();
    }
    return false;
}

}  // namespace

std::vector<Option> gguf_options(std::string_view repo, const std::vector<File>& files) {
    static const std::regex split(R"(^(.*)-(\d{5})-of-(\d{5})\.gguf$)", std::regex::icase);

    // Which projector goes with the options, when the repository reads
    // pictures: full precision before anything rounded off, the half-sized
    // float before the full one.
    const File* projector = nullptr;
    int         rank      = 99;
    for (const File& file : files) {
        const std::string name = lower(std::filesystem::path(file.path).filename().string());
        if (!contains(name, "mmproj") || name.size() < 5 || name.compare(name.size() - 5, 5, ".gguf") != 0) {
            continue;
        }
        const std::string quant = quant_of(name);
        const int r = quant == "F16" ? 0 : quant == "BF16" ? 1 : quant == "Q8_0" ? 2 : quant == "F32" ? 3 : 4;
        if (r < rank) {
            rank      = r;
            projector = &file;
        }
    }

    // Single files, and split sets gathered by what comes before the part
    // number: "x-00001-of-00003.gguf" through "x-00003-of-00003.gguf".
    struct Set {
        std::string       name;
        std::vector<File> parts;
        std::size_t       expected = 1;
    };
    std::map<std::string, Set> sets;
    for (const File& file : files) {
        const std::string leaf = std::filesystem::path(file.path).filename().string();
        const std::string low  = lower(leaf);
        if (low.size() < 5 || low.compare(low.size() - 5, 5, ".gguf") != 0) {
            continue;
        }
        // A projector goes beside a model; an importance matrix is what a
        // quantization was made with; an MTP file is a draft head for
        // speculative decoding. None is a model to talk to.
        if (contains(low, "mmproj") || contains(low, "imatrix") || low.rfind("mtp-", 0) == 0
            || contains(lower(file.path), "mtp/") || draft_head(low)) {
            continue;
        }
        std::smatch match;
        std::string key;
        std::size_t expected = 1;
        if (std::regex_match(leaf, match, split)) {
            key      = std::filesystem::path(file.path).parent_path().string() + "/" + match[1].str();
            expected = static_cast<std::size_t>(std::stoul(match[3].str()));
        } else {
            key = file.path;
        }
        Set& set     = sets[key];
        set.expected = expected;
        set.parts.push_back(file);
        if (set.name.empty()) {
            const std::string quant = quant_of(expected > 1 ? key : leaf);
            set.name = quant.empty() ? std::filesystem::path(leaf).stem().string() : quant;
        }
    }

    std::vector<Option> options;
    std::map<std::string, int> named;
    for (auto& [key, set] : sets) {
        if (set.parts.size() != set.expected) {
            continue;   // a split set missing a part is not something to download
        }
        std::sort(set.parts.begin(), set.parts.end(),
                  [](const File& a, const File& b) { return a.path < b.path; });
        Option option;
        option.name = set.name;
        option.repo = std::string(repo);
        option.files = set.parts;
        if (projector != nullptr) {
            option.files.push_back(*projector);
        }
        for (const File& file : option.files) {
            option.bytes += file.bytes;
        }
        options.push_back(std::move(option));
    }
    // Two of one name -- a quantization in the root and again in a folder --
    // are told apart by the folder.
    for (const Option& option : options) {
        ++named[option.name];
    }
    for (Option& option : options) {
        if (named[option.name] > 1) {
            const std::string folder = std::filesystem::path(option.files.front().path).parent_path().string();
            if (!folder.empty()) {
                option.name += " (" + folder + ")";
            }
        }
    }
    std::sort(options.begin(), options.end(),
              [](const Option& a, const Option& b) { return a.bytes < b.bytes; });
    return options;
}

Option mlx_option(std::string_view repo, const std::vector<File>& files) {
    Option option;
    option.repo = std::string(repo);
    const std::string name = std::string(repo.substr(repo.find('/') == std::string_view::npos ? 0 : repo.find('/') + 1));
    option.name = quant_of(name);
    if (option.name.empty()) {
        option.name = "default";
    }
    for (const File& file : files) {
        const std::string low  = lower(file.path);
        const std::string leaf = lower(std::filesystem::path(file.path).filename().string());
        // The card and its pictures are for a browser, not for the model.
        if (leaf == ".gitattributes" || leaf == "readme.md" || low.rfind("images/", 0) == 0
            || low.rfind("assets/", 0) == 0 || low.rfind("figures/", 0) == 0) {
            continue;
        }
        const std::string ext = std::filesystem::path(leaf).extension().string();
        if (ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".gif" || ext == ".webp" || ext == ".svg") {
            continue;
        }
        if (!safe_relative(file.path)) {
            continue;
        }
        option.files.push_back(file);
        option.bytes += file.bytes;
    }
    return option;
}

Option folder_option(std::string_view repo, const std::vector<File>& files) {
    static constexpr std::array<std::string_view, 7> kinds{".safetensors", ".json", ".jinja", ".txt",
                                                           ".model", ".tiktoken", ".py"};
    const auto top = [](const File& file) {
        return file.path.find_first_of("/\\") == std::string::npos && safe_relative(file.path);
    };
    const auto weights = [](const std::string& low) {
        return low.size() > 12 && low.compare(low.size() - 12, 12, ".safetensors") == 0;
    };
    const bool usual = std::any_of(files.begin(), files.end(), [&](const File& file) {
        const std::string low = lower(file.path);
        return top(file) && weights(low) && low.rfind("consolidated", 0) != 0;
    });
    Option option;
    option.repo = std::string(repo);
    bool any = false;
    for (const File& file : files) {
        const std::string low = lower(file.path);
        const std::string end = std::filesystem::path(low).extension().string();
        if (!top(file) || (weights(low) && usual && low.rfind("consolidated", 0) == 0)
            || (std::find(kinds.begin(), kinds.end(), end) == kinds.end() && low.rfind("license", 0) != 0)) {
            continue;
        }
        any = any || weights(low);
        option.files.push_back(file);
        option.bytes += file.bytes;
    }
    if (!any) {
        option.files.clear();
        option.bytes = 0;
    }
    return option;
}

Option openvino_option(std::string_view repo, const std::vector<File>& files) {
    static constexpr std::array<std::string_view, 9> kWords{"int4", "int8", "fp16", "fp32", "nf4",
                                                            "4bit", "8bit", "cw",   "asym"};
    static constexpr std::array<std::string_view, 5> kBeside{".json", ".jinja", ".txt", ".model", ".tiktoken"};
    Option option;
    option.repo = std::string(repo);
    for (const std::string& word : words_in(name_in(repo))) {
        if (std::find(kWords.begin(), kWords.end(), word) != kWords.end()) {
            option.name += (option.name.empty() ? "" : "-") + word;
        }
    }
    option.name = option.name.empty() ? "default" : option.name;

    bool model = false;
    bool words = false;
    for (const File& file : files) {
        const std::string low = lower(file.path);
        const std::string end = std::filesystem::path(low).extension().string();
        const bool        own = low.rfind("openvino_", 0) == 0 && (end == ".xml" || end == ".bin");
        if (file.path.find_first_of("/\\") != std::string::npos || !safe_relative(file.path)
            || (!own && low.rfind("license", 0) != 0 && std::find(kBeside.begin(), kBeside.end(), end) == kBeside.end())) {
            continue;
        }
        model = model || low == "openvino_model.xml" || low == "openvino_language_model.xml";
        words = words || low == "openvino_tokenizer.xml";
        option.files.push_back(file);
        option.bytes += file.bytes;
    }
    if (!model || !words) {
        option.files.clear();
        option.bytes = 0;
    }
    return option;
}

namespace {

/// How far into `name` its first words are `other`'s too, with the mark after
/// them: "Qwen3-0.6B_int8" beside "qwen3-0.6b.web" goes its own way at "int8".
std::size_t same_start(std::string_view name, std::string_view other) {
    const auto between = [](std::string_view text, std::size_t at) {
        return at >= text.size() || text[at] == '-' || text[at] == '_'
            || (text[at] == '.' && (at + 1 >= text.size() || text[at + 1] < '0' || text[at + 1] > '9'));   // not in "3.5"
    };
    const std::string mine   = lower(name);
    const std::string theirs = lower(other);
    std::size_t       same   = 0;
    for (std::size_t i = 0; i <= mine.size() && i <= theirs.size(); ++i) {
        if (between(mine, i) && between(theirs, i)) {
            same = std::min(i + 1, mine.size());
        } else if (i >= mine.size() || i >= theirs.size() || mine[i] != theirs[i]) {
            break;
        }
    }
    return same;
}

}  // namespace

std::vector<Option> litert_options(std::string_view repo, const std::vector<File>& files) {
    std::vector<Option>      options;
    std::vector<std::string> stems;
    for (const File& file : files) {
        const std::filesystem::path path(file.path);
        if (lower(path.extension().string()) != ".litertlm" || !safe_relative(file.path) || !for_a_chat(path.stem().string())) {
            continue;
        }
        Option option;
        option.repo  = std::string(repo);
        option.files = {file};
        option.bytes = file.bytes;
        options.push_back(std::move(option));
        stems.push_back(path.stem().string());
    }
    // Each is called what sets it apart: what all their names begin with, and
    // the repository's, is on the page already.
    std::map<std::string, int> named;
    for (std::size_t i = 0; i < options.size(); ++i) {
        std::size_t shared = stems.size() > 1 ? stems[i].size() : 0;
        for (std::size_t other = 0; other < stems.size(); ++other) {
            shared = other == i ? shared : std::min(shared, same_start(stems[i], stems[other]));
        }
        shared          = std::max(shared, same_start(stems[i], name_in(repo)));
        options[i].name = shared < stems[i].size() ? stems[i].substr(shared) : stems[i];
        ++named[options[i].name];
    }
    for (Option& option : options) {
        const std::string folder = std::filesystem::path(option.files.front().path).parent_path().string();
        if (named[option.name] > 1 && !folder.empty()) {
            option.name += " (" + folder + ")";
        }
    }
    std::sort(options.begin(), options.end(), [](const Option& a, const Option& b) { return a.bytes < b.bytes; });
    return options;
}

std::pair<std::string, std::string> split_quant(std::string_view name) {
    static constexpr std::array<std::string_view, 29> kWords{
        "awq", "gptq", "gptqmodel", "autoround", "bnb", "unsloth", "int4", "int8", "4bit", "8bit", "nf4", "fp4",
        "fp8", "nvfp4", "mxfp4", "bf16", "fp16", "w4a16", "w8a16", "w8a8", "quantized", "dynamic", "compressed", "tensors",
        "openvino", "ov", "cw", "sym", "asym"};
    std::size_t cut = name.size();
    while (cut > 0) {
        const std::size_t at = name.find_last_of("-_.", cut - 1);
        if (at == std::string_view::npos || at == 0
            || std::find(kWords.begin(), kWords.end(), lower(name.substr(at + 1, cut - at - 1))) == kWords.end()) {
            break;
        }
        cut = at;
    }
    return {std::string(name.substr(0, cut)), std::string(cut < name.size() ? name.substr(cut + 1) : std::string_view())};
}

std::string branches_url(std::string_view id) {
    return std::string(kSite) + "api/models/" + std::string(id) + "/refs";
}

std::vector<std::string> parse_branches(std::string_view json_text) {
    std::vector<std::string> names;
    const json parsed = json::parse(json_text, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
        return names;
    }
    if (const auto branches = parsed.find("branches"); branches != parsed.end() && branches->is_array()) {
        for (const json& branch : *branches) {
            const std::string name = branch.is_object() ? text(branch, "name") : std::string();
            if (!name.empty() && name != "main") {
                names.push_back(name);
            }
        }
    }
    return names;
}

std::string model_url(std::string_view id, std::string_view revision) {
    return std::string(kSite) + "api/models/" + std::string(id)
         + (revision.empty() ? std::string() : "/revision/" + encode(revision)) + "?blobs=true";
}

Detail parse_model(std::string_view json_text, Format format) {
    Detail detail;
    const json parsed = json::parse(json_text, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
        return detail;
    }
    detail.listing = listing_of(parsed);
    const std::vector<File> files = files_of(parsed);
    if (format == Format::Gguf) {
        detail.options = gguf_options(detail.listing.id, files);
        // A GGUF repository reads pictures when it ships a projector, whatever
        // its card says.
        detail.listing.vision = detail.listing.vision
            || std::any_of(files.begin(), files.end(), [](const File& f) { return contains(lower(f.path), "mmproj"); });
    } else if (format == Format::LiteRt) {
        detail.options = litert_options(detail.listing.id, files);
    } else if (format == Format::Mlx || format == Format::OpenVino) {
        Option option = format == Format::Mlx ? mlx_option(detail.listing.id, files) : openvino_option(detail.listing.id, files);
        if (!option.files.empty()) {
            detail.options.push_back(std::move(option));
        }
    } else {
        Option option = folder_option(detail.listing.id, files);
        // By its config.json, which is what tells the two apart on the disk
        // as well. A page that says nothing of it is taken at its word.
        const auto config = parsed.find("config");
        const bool known  = config != parsed.end() && config->is_object() && !config->empty();
        if (!option.files.empty() && (!known || (quant_method(parsed) == "exl3") == (format == Format::Exl3))) {
            if (format == Format::Exl3) {
                option.name = bits_each(detail.listing.name);
            } else {
                option.name = split_quant(detail.listing.name).second;
                option.name = option.name.empty() ? written_in(parsed) : option.name;
            }
            option.method = quant_method(parsed);
            detail.options.push_back(std::move(option));
        }
    }
    return detail;
}

namespace {

/// The most sizes of one model that are looked at, a page of the hub for each.
constexpr std::size_t kMostSizes = 16;

/// The branches of an EXL3 repository, each a size of its model. What the main
/// one does not say of the model, having often no more than a card on it, is
/// taken from the first of them.
void add_branches(Detail& out) {
    util::http::Response refs;
    std::string          ignored;
    if (!get(branches_url(out.listing.id), refs, ignored)) {
        return;   // what is on the main one is still there to download
    }
    std::vector<std::string> names = parse_branches(refs.body);
    names.resize(std::min(names.size(), kMostSizes));
    std::vector<std::string> urls;
    for (const std::string& name : names) {
        urls.push_back(model_url(out.listing.id, name));
    }
    const std::vector<std::string> found = pages(urls);
    for (std::size_t i = 0; i < found.size(); ++i) {
        Detail branch = parse_model(found[i], Format::Exl3);
        for (Option& option : branch.options) {
            option.name     = names[i];
            option.revision = names[i];
            out.options.push_back(std::move(option));
        }
        Listing&       has  = out.listing;
        const Listing& says = branch.listing;
        has.architecture = has.architecture.empty() ? says.architecture : has.architecture;
        has.license      = has.license.empty() ? says.license : has.license;
        has.params_b     = has.params_b > 0.0 ? has.params_b : says.params_b;
        has.vision       = has.vision || says.vision;
        has.tools        = has.tools || says.tools;
        has.reasoning    = has.reasoning || says.reasoning;
    }
}

/// An MLX, a Safetensors or an OpenVINO repository is a model in one
/// quantization; its others are repositories of their own, by the same author,
/// named alike but for the bits. Asked for so the choice is there the way a
/// GGUF repository's quants are.
void add_siblings(Detail& out, Format format) {
    const auto base_of = [format](const std::string& name) {
        return format == Format::Mlx ? without_quant(name) : split_quant(name).first;
    };
    const std::string base = base_of(out.listing.name);
    if (base.empty() || out.listing.author.empty()) {
        return;
    }
    util::http::Response siblings;
    std::string          ignored;
    if (!get(std::string(kSite) + "api/models?filter=" + std::string(format_id(format)) + "&limit=30&author="
                 + encode(out.listing.author) + "&search=" + encode(base),
             siblings, ignored)) {
        return;   // the one asked for is still there to download
    }
    std::vector<std::string> urls;
    for (const Listing& sibling : parse_search(siblings.body, "", format).listings) {
        if (sibling.id != out.listing.id && base_of(sibling.name) == base && urls.size() < kMostSizes) {
            urls.push_back(model_url(sibling.id));
        }
    }
    for (const std::string& page : pages(urls)) {
        for (Option& option : parse_model(page, format).options) {
            out.options.push_back(std::move(option));
        }
    }
}

}  // namespace

bool model(std::string_view id, Format format, Detail& out, std::string& error) {
    util::http::Response response;
    if (!get(model_url(id), response, error)) {
        return false;
    }
    out = parse_model(response.body, format);
    if (out.listing.id.empty()) {
        error = "Hugging Face did not describe " + std::string(id);
        return false;
    }
    if (format == Format::Gguf || format == Format::LiteRt) {
        return true;
    }
    if (format == Format::Exl3) {
        add_branches(out);
    } else {
        add_siblings(out, format);
    }
    // Two of one name are told apart by the repository each is.
    std::map<std::string, int> named;
    for (const Option& option : out.options) {
        ++named[option.name];
    }
    for (Option& option : out.options) {
        if (named[option.name] > 1 && option.repo != out.listing.id) {
            option.name += " (" + option.repo.substr(option.repo.find('/') + 1) + ")";
        }
    }
    std::sort(out.options.begin(), out.options.end(),
              [](const Option& a, const Option& b) { return a.bytes < b.bytes; });
    return true;
}

std::string readme_url(std::string_view id) {
    return std::string(kSite) + std::string(id) + "/raw/main/README.md";
}

bool readme(std::string_view id, std::string& out, std::string& error) {
    util::http::Request request;
    request.url             = readme_url(id);
    request.timeout_seconds = 20;
    const util::http::Response response = util::http::send(request);
    if (response.status == 404) {
        out.clear();   // no card is an answer, not a failure
        return true;
    }
    if (!response.ok()) {
        error = "Hugging Face could not be reached (" + response.reason() + ")";
        return false;
    }
    out = response.body;
    return true;
}

void add_card(Machine& machine, std::uint64_t memory) {
    ++machine.gpus;
    // What a desktop keeps for itself on a card that drives a screen, and
    // what any card needs beside a model's weights for its own work. Not
    // on a Mac, whose figure is already the share a model may have.
    const std::uint64_t keep = machine.apple ? 0 : 512ULL << 20;
    const std::uint64_t room = memory > keep ? memory - keep : 0;
    machine.vram += room;
    machine.largest = std::max(machine.largest, room);
}

Machine this_machine() {
    Machine machine;
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
    machine.apple = true;
#endif
    for (const ComputeDevice& gpu : gpu_devices()) {
        add_card(machine, gpu.memory_total);
    }
    std::uint64_t used  = 0;
    std::uint64_t total = 0;
    if (util::system_memory(used, total)) {
        machine.ram = total;
    }
    return machine;
}

std::string_view fit_id(Fit fit) {
    switch (fit) {
        case Fit::Gpu:      return "gpu";
        case Fit::Partial:  return "partial";
        case Fit::Cpu:      return "cpu";
        case Fit::TooLarge: return "large";
        case Fit::MacOnly:  return "mac";
        case Fit::Nowhere:  return "none";
    }
    return "large";
}

Fit fit(std::uint64_t bytes, Format format, const Machine& machine, const Runs& runs) {
    // The weights, and room beside them for the context and the work of a
    // reply: a twentieth more and a gigabyte, which is what a model at its
    // default context takes on top of its file.
    const std::uint64_t need = bytes + bytes / 20 + kGiB;
    // What the machine can lend beyond the cards: most of its memory, less
    // what the system and everything else open are using.
    const std::uint64_t spare = machine.ram > 4 * kGiB ? (machine.ram - 4 * kGiB) * 4 / 5 : 0;

    if (format == Format::Mlx) {
        if (!machine.apple) {
            return Fit::MacOnly;
        }
        // One memory, with a share of it a model may have on the GPU.
        const std::uint64_t room = machine.vram > 0 ? machine.vram : machine.ram * 3 / 4;
        return need <= room ? Fit::Gpu : Fit::TooLarge;
    }
    if (!runs.divides) {
        const std::uint64_t card = machine.largest > 0 ? machine.largest : machine.vram;
        if (machine.gpus > 0 && need <= card) {
            return Fit::Gpu;
        }
        return !runs.card_only && need <= spare ? Fit::Cpu : Fit::TooLarge;
    }
    if (machine.gpus > 0 && need <= machine.vram) {
        return Fit::Gpu;
    }
    if (machine.gpus > 0 && need <= machine.vram + spare) {
        return Fit::Partial;
    }
    if (need <= spare) {
        return Fit::Cpu;
    }
    return Fit::TooLarge;
}

std::filesystem::path destination(const std::filesystem::path& models_dir, std::string_view repo,
                                  std::string_view revision) {
    // An author and a name, each a folder; anything in them that is not a
    // plain name becomes one.
    const auto clean = [](std::string part) {
        for (char& c : part) {
            if (c == '/' || c == '\\' || c == ':' || static_cast<unsigned char>(c) < 32) {
                c = '_';
            }
        }
        if (part.empty() || part == "." || part == "..") {
            part = "_";
        }
        return part;
    };
    const std::string branch = revision.empty() ? std::string() : "-" + std::string(revision);
    const std::size_t slash = repo.find('/');
    if (slash == std::string_view::npos) {
        return models_dir / clean(std::string(repo) + branch);
    }
    return models_dir / clean(std::string(repo.substr(0, slash))) / clean(std::string(repo.substr(slash + 1)) + branch);
}

std::filesystem::path landing(const std::filesystem::path& folder, const File& file, Format format) {
    if (format == Format::Gguf || format == Format::LiteRt || !safe_relative(file.path)) {
        return folder / std::filesystem::path(file.path).filename();
    }
    return folder / std::filesystem::path(file.path);
}

std::string file_url(std::string_view repo, std::string_view path, std::string_view revision) {
    std::string url = std::string(kSite) + std::string(repo) + "/resolve/"
                    + (revision.empty() ? std::string("main") : encode(revision)) + "/";
    std::size_t start = 0;
    while (start <= path.size()) {
        const std::size_t slash = path.find('/', start);
        url += encode(path.substr(start, slash == std::string_view::npos ? std::string_view::npos : slash - start));
        if (slash == std::string_view::npos) {
            break;
        }
        url += '/';
        start = slash + 1;
    }
    return url;
}

std::string repository_url(std::string_view id) {
    // Each half of the name encoded: a hint is the names of two folders on
    // this machine, which can hold anything.
    const std::size_t slash = id.find('/');
    const std::string path  = slash == std::string_view::npos
                            ? encode(id) : encode(id.substr(0, slash)) + "/" + encode(id.substr(slash + 1));
    return std::string(kSite) + "api/models/" + path
         + "?blobs=true&expand%5B%5D=siblings&expand%5B%5D=private&expand%5B%5D=disabled";
}

Repository parse_repository(std::string_view json_text) {
    Repository repository;
    const json parsed = json::parse(json_text, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
        return repository;
    }
    const auto flagged = [&parsed](const char* key) {
        const auto found = parsed.find(key);
        return found != parsed.end() && found->is_boolean() && found->get<bool>();
    };
    repository.id    = text(parsed, "id");
    repository.open  = !repository.id.empty() && !flagged("private") && !flagged("disabled");
    repository.files = files_of(parsed);
    return repository;
}

std::string matching_file(const std::vector<File>& files, std::string_view sha256, std::uint64_t bytes,
                          std::string_view prefer) {
    static const std::regex split(R"(^(.*)-(\d{5})-of-(\d{5})\.gguf$)");
    std::string chosen;
    for (const File& file : files) {
        const std::string leaf = std::filesystem::path(file.path).filename().string();
        if (file.sha256.empty() || file.sha256 != sha256 || leaf.size() < 5
            || leaf.compare(leaf.size() - 5, 5, ".gguf") != 0) {
            continue;
        }
        std::uint64_t size = file.bytes;
        std::smatch   match;
        if (std::regex_match(leaf, match, split)) {
            // Only a first part is hashed, and the size is the whole set's.
            if (match[2].str() != "00001") {
                continue;
            }
            const std::string folder = file.path.substr(0, file.path.size() - leaf.size());
            const int         count  = std::stoi(match[3].str());
            bool              whole  = count > 0;
            size = 0;
            for (int n = 1; n <= count && whole; ++n) {
                char part[32];
                std::snprintf(part, sizeof(part), "-%05d-of-%05d.gguf", n, count);
                const std::string path = folder + match[1].str() + part;
                const auto at = std::find_if(files.begin(), files.end(), [&path](const File& f) { return f.path == path; });
                whole = at != files.end();
                size += whole ? at->bytes : 0;
            }
            if (!whole) {
                continue;
            }
        }
        if (size == bytes && (chosen.empty() || leaf == prefer)) {
            chosen = leaf;
        }
    }
    return chosen;
}

std::string search_name(std::string_view file) {
    static const std::regex part(R"(-\d{5}-of-\d{5}$)");
    std::string stem = std::filesystem::path(std::string(file)).filename().string();
    if (stem.size() > 5 && lower(stem.substr(stem.size() - 5)) == ".gguf") {
        stem.resize(stem.size() - 5);
    }
    stem = std::regex_replace(stem, part, "");
    const std::string base = without_quant(stem);
    return base.empty() ? stem : base;
}

bool find_public(std::string_view hint, std::string_view file, std::string_view sha256, std::uint64_t bytes,
                 Found& out, std::string& error) {
    // How many of a search's repositories are looked in, the most downloaded
    // first: the copies people fetch are those, and each is a request.
    constexpr int kLooked = 5;
    out = Found{};
    std::vector<std::string> asked;
    // One repository looked in. False only when the hub did not answer: one
    // that is not there, or not open, is simply not where the file is.
    const auto look = [&](std::string_view id) {
        const std::string key = lower(id);
        if (std::find(asked.begin(), asked.end(), key) != asked.end()) {
            return true;
        }
        asked.push_back(key);
        util::http::Request request;
        request.url             = repository_url(id);
        request.headers         = {{"Accept", "application/json"}};
        request.timeout_seconds = 20;
        const util::http::Response response = util::http::send(request);
        if (!response.error.empty() || response.status == 0 || response.status == 408 || response.status == 429
            || response.status >= 500) {
            error = "Hugging Face could not be reached (" + response.reason() + ")";
            return false;
        }
        if (!response.ok()) {
            return true;
        }
        const Repository repository = parse_repository(response.body);
        if (repository.open) {
            if (std::string name = matching_file(repository.files, sha256, bytes, file); !name.empty()) {
                out = Found{repository.id, std::move(name)};
            }
        }
        return true;
    };
    if (!hint.empty()) {
        if (!look(hint)) {
            return false;
        }
        if (!out.repo.empty()) {
            return true;
        }
    }
    const std::string query = search_name(file);
    if (query.empty()) {
        return true;
    }
    Page page;
    if (!search(search_url(query, Format::Gguf, Sort::Downloads, 10), page, error)) {
        return false;
    }
    int looked = 0;
    for (const Listing& listing : page.listings) {
        if (looked++ == kLooked) {
            break;
        }
        if (!look(listing.id)) {
            return false;
        }
        if (!out.repo.empty()) {
            return true;
        }
    }
    return true;
}

}  // namespace crucible::market
