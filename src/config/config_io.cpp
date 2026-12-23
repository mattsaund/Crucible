// SPDX-License-Identifier: MIT
//
// Reading and writing config.json.
//
// Kept separate from the Config type itself so the rules about *what* a setting
// means stay in config.cpp, and the rules about how it survives a round trip
// to disk stay here.
//
// Loading is forgiving on purpose: a single mistyped field costs that field,
// not the other eight experts, and every problem is collected as a warning the
// UI can show rather than thrown.
#include "crucible/config/config.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <optional>
#include <random>
#include <span>
#include <string_view>
#include <system_error>
#include <nlohmann/json.hpp>

#include "crucible/llm/model_catalog.hpp"
#include "crucible/config/paths.hpp"

namespace crucible {

/// Defined below, declared here because both save_config's neighbor and
/// load_config call it and they sit on either side of it.
Config config_from_json(const nlohmann::json& doc, std::vector<std::string>& warnings);

namespace {

using json = nlohmann::json;

/// MCP servers as the file keeps them.
json mcp_json(const std::vector<McpServer>& servers) {
    json out = json::array();
    for (const McpServer& server : servers) {
        out.push_back(json{{"name", server.name}, {"command", server.command}, {"args", server.args},
                           {"env", server.env}, {"enabled", server.enabled}});
    }
    return out;
}

std::vector<McpServer> mcp_from_json(const json& doc, std::vector<std::string>& warnings) {
    std::vector<McpServer> out;
    if (!doc.is_array()) {
        warnings.emplace_back("tools.mcp: not a list of servers (ignored)");
        return out;
    }
    // Every field by its type, never value(): value() throws on a field of
    // the wrong type -- "enabled": "true", an "env" written as a list -- and
    // one entry edited by hand ended every start before the window opened.
    const auto text = [](const json& one, const char* key) {
        const auto it = one.find(key);
        return it != one.end() && it->is_string() ? it->get<std::string>() : std::string();
    };
    for (const json& one : doc) {
        if (!one.is_object() || text(one, "name").empty() || text(one, "command").empty()) {
            warnings.emplace_back("tools.mcp: a server with no name or no command (skipped)");
            continue;
        }
        McpServer server;
        server.name    = text(one, "name");
        server.command = text(one, "command");
        if (const auto enabled = one.find("enabled"); enabled != one.end()) {
            if (enabled->is_boolean()) {
                server.enabled = enabled->get<bool>();
            } else {
                warnings.emplace_back("tools.mcp: " + server.name + ": enabled is not true or false");
            }
        }
        if (const auto args = one.find("args"); args != one.end() && args->is_array()) {
            for (const json& arg : *args) {
                if (arg.is_string()) {
                    server.args.push_back(arg.get<std::string>());
                }
            }
        }
        if (const auto env = one.find("env"); env != one.end() && env->is_object()) {
            for (auto it = env->begin(); it != env->end(); ++it) {
                if (it.value().is_string()) {
                    server.env[it.key()] = it.value().get<std::string>();
                }
            }
        }
        out.push_back(std::move(server));
    }
    return out;
}

/// Read one optional field, leaving the destination untouched when the key is
/// absent or holds the wrong type. A malformed entry is reported and skipped
/// rather than aborting the load -- a typo in one expert should not stop the
/// other eight from working.
template <typename T>
void read_field(const json& obj, const char* key, T& dest,
                std::string_view context, std::vector<std::string>& warnings) {
    const auto it = obj.find(key);
    if (it == obj.end() || it->is_null()) {
        return;
    }
    try {
        dest = it->get<T>();
    } catch (const json::exception& e) {
        warnings.emplace_back(std::string(context) + "." + key + ": " + e.what()
                              + " (keeping the default)");
    }
}

void read_model_params(const json& obj, ModelParams& params,
                       std::string_view context, std::vector<std::string>& warnings) {
    read_field(obj, "model",          params.model,          context, warnings);
    read_field(obj, "provider",       params.provider,       context, warnings);
    read_field(obj, "n_gpu_layers",   params.n_gpu_layers,   context, warnings);
    read_field(obj, "main_gpu",       params.main_gpu,       context, warnings);
    read_field(obj, "split_mode",     params.split_mode,     context, warnings);
    read_field(obj, "tensor_split",   params.tensor_split,   context, warnings);
    read_field(obj, "n_ctx",          params.n_ctx,          context, warnings);
    read_field(obj, "n_batch",        params.n_batch,        context, warnings);
    read_field(obj, "n_threads",      params.n_threads,      context, warnings);
    read_field(obj, "flash_attn",     params.flash_attn,     context, warnings);
    read_field(obj, "temperature",    params.temperature,    context, warnings);
    read_field(obj, "top_p",          params.top_p,          context, warnings);
    read_field(obj, "top_k",          params.top_k,          context, warnings);
    read_field(obj, "min_p",          params.min_p,          context, warnings);
    read_field(obj, "repeat_penalty", params.repeat_penalty, context, warnings);
    read_field(obj, "repeat_last_n",  params.repeat_last_n,  context, warnings);
    read_field(obj, "max_tokens",     params.max_tokens,     context, warnings);
    read_field(obj, "seed",           params.seed,           context, warnings);
}


/// Keep `value` when it is one of `allowed` or empty, and say so and empty it
/// otherwise: an effort or a thinking setting nobody can be asked for is the
/// model's own default, not a request a template might refuse.
void keep_one_of(std::string& value, std::span<const std::string_view> allowed, std::string_view context,
                 std::string_view key, std::vector<std::string>& warnings) {
    if (value.empty() || std::find(allowed.begin(), allowed.end(), value) != allowed.end()) {
        return;
    }
    warnings.emplace_back(std::string(context) + "." + std::string(key) + ": \"" + value
                          + "\" is not a setting it takes (keeping the default)");
    value.clear();
}

/// The words an effort may be: the scale in llm/reasoning.hpp, which config
/// does not reach down to.
constexpr std::array<std::string_view, 6> kEfforts{"minimal", "low", "medium", "high", "xhigh", "max"};
constexpr std::array<std::string_view, 2> kThinking{"on", "off"};

/// An effort of "none" is no thinking at all, as 1.6.0 read it and as
/// somebody may still have written it by hand. Thinking is a switch of its
/// own now: off, unless the switch was set as well, and the effort left to
/// the model.
void none_is_no_thinking(std::string& effort, std::string& thinking) {
    if (effort != "none") {
        return;
    }
    effort.clear();
    if (thinking.empty()) {
        thinking = "off";
    }
}

/// Identity fields for one seat.
///
/// Always written in full. This used to omit them for a seat that matched one
/// of the nine Crucible shipped, reconstructing it from the built-in table on
/// the way back in. There is no built-in table any more -- every expert is one
/// the user made -- so there is nothing to reconstruct from and the file has to
/// carry the whole seat.
void write_expert_identity(json& entry, const Expert& expert) {
    entry["name"]     = expert.name;
    entry["tag"]      = expert.tag;
    entry["blurb"]    = expert.blurb;
    entry["examples"] = expert.examples;
    entry["keywords"] = expert.keywords;
}

/// Rebuild one seat from its entry. Returns false when there is not enough to
/// work with, which is reported as a warning and skips that seat only.
bool read_expert_identity(const json& entry, const ExpertId& id, Expert& expert,
                          std::vector<std::string>& warnings) {
    expert    = Expert{};
    expert.id = id;

    read_field(entry, "name",     expert.name,     id, warnings);
    read_field(entry, "tag",      expert.tag,      id, warnings);
    read_field(entry, "blurb",    expert.blurb,    id, warnings);
    read_field(entry, "examples", expert.examples, id, warnings);
    // An "origin" a seat may still carry, from when a build could make one
    // for itself, is read by nothing: the seat is an expert like any other,
    // and the next save drops the line.
    read_field(entry, "keywords", expert.keywords, id, warnings);

    if (expert.name.empty()) {
        expert.name = id;
    }
    if (expert.blurb.empty()) {
        warnings.emplace_back(id + ": no \"blurb\", so the delegator has nothing to "
                                   "route on, so this expert was skipped");
        return false;
    }
    return true;
}

/// Round a float before serializing it.
///
/// A float widened to double prints as 0.05000000074505806, which is correct
/// and unreadable. The config is meant to be edited by hand, so trim the noise.
double tidy(float value) {
    return std::round(static_cast<double>(value) * 10000.0) / 10000.0;
}

/// The API server's block, the same in a saved file and a new one.
json server_json(const ServerConfig& server) {
    return json{
        {"enabled",         server.enabled},
        {"model",           server.model},
        {"provider",        server.provider},
        {"embeddings",      server.embeddings},
        {"port",            server.port},
        {"network",         server.network},
        {"api_key",         server.api_key},
        {"https",           server.https},
        {"certificate",     server.certificate},
        {"certificate_key", server.certificate_key},
    };
}

/// `include_model` is false for the `defaults` block, which describes how to
/// load models rather than naming one.
json model_params_to_json(const ModelParams& params, bool include_model = true) {
    json out = json{
        {"n_gpu_layers",   params.n_gpu_layers},
        {"main_gpu",       params.main_gpu},
        {"split_mode",     params.split_mode},
        {"n_ctx",          params.n_ctx},
        {"n_batch",        params.n_batch},
        {"n_threads",      params.n_threads},
        {"flash_attn",     params.flash_attn},
        {"temperature",    tidy(params.temperature)},
        {"top_p",          tidy(params.top_p)},
        {"top_k",          params.top_k},
        {"min_p",          tidy(params.min_p)},
        {"repeat_penalty", tidy(params.repeat_penalty)},
        {"repeat_last_n",  params.repeat_last_n},
        {"max_tokens",     params.max_tokens},
    };
    if (include_model) {
        out["model"] = params.model;
    }
    return out;
}

}  // namespace

/// The configuration as the file would hold it.
///
/// Split out from save_config so that the API can hand the same document to
/// an interface without a second serializer beside this one. Two writers for
/// one format drift, and the settings screen reading a shape the file does
/// not use is the kind of difference nobody finds until a field stops saving.
json config_to_json(const Config& config) {
    // An array, not an object: the order seats are drawn in is the order they
    // are listed here, and a JSON object has no order to preserve.
    json experts = json::array();
    for (const Expert& seat : config.roster.experts()) {
        json entry = json::object();
        entry["id"] = seat.id;
        write_expert_identity(entry, seat);

        const ModelParams& params = config.expert(seat.id);
        entry["model"] = params.model;
        // Only for a seat that is answered somewhere else. A local seat with a
        // "provider": "" line would be a line every reader has to learn to
        // ignore.
        if (params.remote()) {
            entry["provider"] = params.provider;
        }

        // Only write fields that differ from `defaults`. Round-tripping every
        // field would turn a ten-line config into a hundred-line one the first
        // time the user saved from the settings screen.
        const ModelParams& base = config.defaults;
        if (params.n_ctx          != base.n_ctx)          { entry["n_ctx"]          = params.n_ctx; }
        if (params.n_batch        != base.n_batch)        { entry["n_batch"]        = params.n_batch; }
        if (params.n_threads      != base.n_threads)      { entry["n_threads"]      = params.n_threads; }
        if (params.n_gpu_layers   != base.n_gpu_layers)   { entry["n_gpu_layers"]   = params.n_gpu_layers; }
        if (params.main_gpu       != base.main_gpu)       { entry["main_gpu"]       = params.main_gpu; }
        if (params.split_mode     != base.split_mode)     { entry["split_mode"]     = params.split_mode; }
        if (params.flash_attn     != base.flash_attn)     { entry["flash_attn"]     = params.flash_attn; }
        if (params.temperature    != base.temperature)    { entry["temperature"]    = params.temperature; }
        if (params.top_p          != base.top_p)          { entry["top_p"]          = params.top_p; }
        if (params.top_k          != base.top_k)          { entry["top_k"]          = params.top_k; }
        if (params.min_p          != base.min_p)          { entry["min_p"]          = params.min_p; }
        if (params.repeat_penalty != base.repeat_penalty) { entry["repeat_penalty"] = tidy(params.repeat_penalty); }
        if (params.repeat_last_n  != base.repeat_last_n)  { entry["repeat_last_n"]  = params.repeat_last_n; }
        if (params.max_tokens     != base.max_tokens)     { entry["max_tokens"]     = params.max_tokens; }
        // A seat's own effort and thinking, only when it has them: empty is
        // "as the box says", which is what most seats are.
        if (!params.effort.empty())   { entry["effort"]   = params.effort; }
        if (!params.thinking.empty()) { entry["thinking"] = params.thinking; }
        if (!params.runtime.empty())  { entry["runtime"]  = params.runtime; }

        experts.push_back(std::move(entry));
    }

    // Written even when empty, so the file shows that the key exists and that
    // nobody has added one.
    json providers = json::array();
    for (const Provider& provider : config.providers) {
        providers.push_back(json{
            {"id",       provider.id},
            {"name",     provider.name},
            {"kind",     provider.kind},
            {"base_url", provider.base_url},
            {"api_key",  provider.api_key},
            {"models",   provider.models},
        });
    }

    const json doc{
        {"$schema_note",
         "Crucible config. Models live in \"models_dir\"; each expert names a file "
         "inside it. An absolute or ~-path is also accepted. Anything an expert "
         "leaves out is inherited from \"defaults\". Experts are listed in the order "
         "they are drawn. Crucible ships none: add one in Settings, Experts, or write "
         "an entry with an \"id\", a \"name\" and a \"blurb\". An expert with a "
         "\"provider\" is answered by that provider rather than by a file here. "
         "Everything in this file can be changed from the Settings screen."},
        {"models_dir",    config.models_dir},
        {"system_prompt", config.system_prompt},
        {"reasoning_effort", config.reasoning_effort},
        {"thinking",      config.thinking},
        {"router",        model_params_to_json(config.router)},
        {"defaults",      model_params_to_json(config.defaults, /*include_model=*/false)},
        {"experts",       experts},
        {"providers",     providers},
        {"runtimes",      json(config.runtimes)},
        {"gpu", json{
            {"mode",      config.gpu.mode},
            {"priority",  config.gpu.priority},
            {"main_gpu",  config.gpu.main_gpu},
            {"gpu_only",  config.gpu.gpu_only},
            {"vram_only", config.gpu.vram_only},
        }},
        {"routing", json{
            {"min_confidence",       tidy(config.routing.min_confidence)},
            {"default_expert",       config.routing.default_expert},
            {"keep_delegator_loaded", config.routing.keep_delegator_loaded},
        }},
        {"tools", json{
            {"web_search",      config.tools.web_search},
            {"search_provider", config.tools.search_provider},
            {"search_endpoint", config.tools.search_endpoint},
            {"search_api_key",  config.tools.search_api_key},
            {"search_results",  config.tools.search_results},
            {"search_timeout",  config.tools.search_timeout},
            {"search_rounds",   config.tools.search_rounds},
            {"actions",         config.tools.actions},
            {"auto_edits",       config.tools.auto_edits},
            {"overflow",         config.tools.overflow},
            {"workshop_timeout", config.tools.workshop_timeout},
            {"computer_control", config.tools.computer_control},
            {"mcp",              mcp_json(config.tools.mcp)},
        }},
        {"ui", json{
            {"check_updates",  config.ui.check_updates},
            {"prereleases",    config.ui.prereleases},
            {"runtime_updates", config.ui.runtime_updates},
            {"source_dir",     config.ui.source_dir},
            {"font",           config.ui.font},
        }},
        {"server", server_json(config.server)},
    };
    return doc;
}

bool save_config(const Config& config, const std::filesystem::path& file) {
    const json doc = config_to_json(config);

    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);

    // Write to a sibling temp file and rename, so an interrupted save cannot
    // leave the user with a truncated config and no way back into the app.
    // Named for this save alone: the app and cruciblecli may both be saving.
    const std::filesystem::path temp = file.string() + "." + std::to_string(std::random_device{}()) + ".tmp";
    {
        std::ofstream out(temp);
        if (!out) {
            return false;
        }
        out << doc.dump(2, ' ', false, nlohmann::json::error_handler_t::replace) << '\n';
        if (!out.good()) {
            return false;
        }
    }

    std::filesystem::rename(temp, file, ec);
    if (ec) {
        // Rename can fail across filesystems; fall back to a direct write.
        std::ofstream out(file);
        if (!out) {
            std::filesystem::remove(temp, ec);
            return false;
        }
        out << doc.dump(2, ' ', false, nlohmann::json::error_handler_t::replace) << '\n';
        std::filesystem::remove(temp, ec);
        return out.good();
    }
    return true;
}

std::string config_to_json_text(const Config& config) {
    return config_to_json(config).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

Config config_from_json_text(std::string_view text, std::vector<std::string>& warnings) {
    const json doc = json::parse(text, nullptr, /*allow_exceptions=*/false);
    if (doc.is_discarded() || !doc.is_object()) {
        warnings.emplace_back("not a configuration object, so the defaults are used");
        return Config{};
    }
    return config_from_json(doc, warnings);
}

bool save_config(const Config& config) {
    return save_config(config, paths::config_file());
}

namespace {

/// What tells one entry of a list from another: experts and providers have an
/// id, and an MCP server a name.
std::string entry_key(const json& entry) {
    if (!entry.is_object()) {
        return {};
    }
    for (const char* key : {"id", "name"}) {
        if (const auto found = entry.find(key); found != entry.end() && found->is_string()) {
            return *found;
        }
    }
    return {};
}

bool keyed_list(const json& list) {
    return list.is_array()
        && std::all_of(list.begin(), list.end(), [](const json& one) { return !entry_key(one).empty(); });
}

const json* entry_named(const json& list, const std::string& key) {
    for (const json& one : list) {
        if (entry_key(one) == key) {
            return &one;
        }
    }
    return nullptr;
}

/// Three versions of one value, as a merge sees them. A key or an entry that
/// is not there is null.
json merge_three(const json& base, const json& mine, const json& theirs) {
    if (mine == base) {
        return theirs;
    }
    if (theirs == base || theirs == mine) {
        return mine;
    }
    static const json nothing;
    if (mine.is_object() && theirs.is_object()) {
        json out = json::object();
        const auto in = [](const json& object, const std::string& key) -> const json& {
            if (object.is_object()) {
                if (const auto found = object.find(key); found != object.end()) {
                    return *found;
                }
            }
            return nothing;
        };
        for (const auto& [key, value] : mine.items()) {
            if (json merged = merge_three(in(base, key), value, in(theirs, key)); !merged.is_null()) {
                out[key] = std::move(merged);
            }
        }
        for (const auto& [key, value] : theirs.items()) {
            if (!mine.contains(key)) {
                if (json merged = merge_three(in(base, key), nothing, value); !merged.is_null()) {
                    out[key] = std::move(merged);
                }
            }
        }
        return out;
    }
    // A list of named things, entry by entry, in this side's order, with what
    // the other side added after them. Any other list is one value.
    if (keyed_list(mine) && keyed_list(theirs) && (base.is_null() || keyed_list(base))) {
        static const json no_list = json::array();
        const json& before = base.is_array() ? base : no_list;
        const auto  found  = [](const json* entry) -> const json& { return entry != nullptr ? *entry : nothing; };
        json out = json::array();
        for (const json& one : mine) {
            const std::string key = entry_key(one);
            if (json merged = merge_three(found(entry_named(before, key)), one, found(entry_named(theirs, key)));
                !merged.is_null()) {
                out.push_back(std::move(merged));
            }
        }
        for (const json& one : theirs) {
            const std::string key = entry_key(one);
            if (entry_named(mine, key) == nullptr) {
                if (json merged = merge_three(found(entry_named(before, key)), nothing, one); !merged.is_null()) {
                    out.push_back(std::move(merged));
                }
            }
        }
        return out;
    }
    return mine;
}

}  // namespace

std::optional<Config> merge_saved_config(const Config& base, const Config& mine, std::string_view saved) {
    const json on_disk = json::parse(saved, nullptr, /*allow_exceptions=*/false);
    if (on_disk.is_discarded() || !on_disk.is_object()) {
        return std::nullopt;
    }
    std::vector<std::string> warnings;
    // All three through the one serializer, so that a value written another
    // way by hand does not read as a change.
    const json theirs = config_to_json(config_from_json(on_disk, warnings));
    const json before = config_to_json(base);
    if (theirs == before) {
        return std::nullopt;
    }
    const json own    = config_to_json(mine);
    const json merged = merge_three(before, own, theirs);
    if (merged == own) {
        return std::nullopt;
    }
    return config_from_json(merged, warnings);
}

void write_default_config(const std::filesystem::path& file) {
    Config defaults;

    // An empty list, written explicitly rather than left out.
    //
    // Crucible ships no experts, and the key being present and empty is what
    // says so: the reader takes an "experts" key at its word, so this is a
    // blank roster the user fills rather than an omission it might one day be
    // tempted to fill for them.
    json experts = json::array();
    for (const Expert& seat : defaults.roster.experts()) {
        json entry = json::object();
        entry["id"] = seat.id;
        entry["model"] = "";
        experts.push_back(std::move(entry));
    }

    ModelParams router_defaults;
    router_defaults.n_ctx       = 4096;
    router_defaults.temperature = 0.0F;   // greedy: routing wants determinism
    router_defaults.max_tokens  = 16;

    const json doc{
        {"$schema_note",
         "Crucible config. Drop your GGUF files in \"models_dir\" and name one per "
         "expert below. An absolute or ~-path also works. Anything an expert "
         "leaves out is inherited from \"defaults\". Experts are listed in the order "
         "they are drawn. Crucible ships none: add one in Settings, Experts, or write "
         "an entry with an \"id\", a \"name\" and a \"blurb\". An expert with a "
         "\"provider\" is answered by that provider rather than by a file here. "
         "Everything in this file can be changed from the Settings screen."},
        {"models_dir", paths::models_dir().string()},
        {"system_prompt", defaults.system_prompt},
        {"reasoning_effort", defaults.reasoning_effort},
        {"thinking", defaults.thinking},
        {"router", model_params_to_json(router_defaults)},
        {"defaults", model_params_to_json(defaults.defaults, /*include_model=*/false)},
        {"experts", experts},
        {"providers", json::array()},
        {"runtimes", json::object()},
        {"gpu", json{
            {"mode",      defaults.gpu.mode},
            {"priority",  defaults.gpu.priority},
            {"main_gpu",  defaults.gpu.main_gpu},
            {"gpu_only",  defaults.gpu.gpu_only},
            {"vram_only", defaults.gpu.vram_only},
        }},
        {"routing", json{
            {"min_confidence",       defaults.routing.min_confidence},
            {"default_expert",       defaults.routing.default_expert},
            {"keep_delegator_loaded", defaults.routing.keep_delegator_loaded},
        }},
        {"tools", json{
            {"web_search",      defaults.tools.web_search},
            {"search_provider", defaults.tools.search_provider},
            {"search_endpoint", defaults.tools.search_endpoint},
            {"search_api_key",  defaults.tools.search_api_key},
            {"search_results",  defaults.tools.search_results},
            {"search_timeout",  defaults.tools.search_timeout},
            {"search_rounds",   defaults.tools.search_rounds},
            {"actions",         defaults.tools.actions},
            {"auto_edits",       defaults.tools.auto_edits},
            {"overflow",         defaults.tools.overflow},
            {"workshop_timeout", defaults.tools.workshop_timeout},
            {"computer_control", defaults.tools.computer_control},
        }},
        {"ui", json{
            {"check_updates",  defaults.ui.check_updates},
            {"prereleases",    defaults.ui.prereleases},
            {"runtime_updates", defaults.ui.runtime_updates},
            {"source_dir",     defaults.ui.source_dir},
            {"font",           defaults.ui.font},
        }},
        {"server", server_json(defaults.server)},
    };

    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);

    std::ofstream out(file);
    if (out) {
        out << doc.dump(2, ' ', false, nlohmann::json::error_handler_t::replace) << '\n';
    }
}

Config load_config(const std::filesystem::path& file, std::vector<std::string>& warnings) {
    Config config;

    std::error_code missing_ec;
    if (!std::filesystem::exists(file, missing_ec)) {
        // Written only when it is truly not there: a folder that cannot be
        // read is not a reason to write over what may be in it.
        if (!missing_ec) {
            write_default_config(file);
        }
        // A freshly written default has no models in it; the UI turns that into
        // a "point me at some GGUFs" screen rather than an error.
        config.router.n_ctx       = 4096;
        config.router.temperature = 0.0F;   // greedy: same prompt, same expert
        config.router.max_tokens  = 16;
        return config;
    }

    json doc;
    try {
        std::ifstream in(file);
        in >> doc;
    } catch (const json::exception& e) {
        warnings.emplace_back("could not parse " + file.string() + ": " + e.what()
                              + ". The built-in defaults are used");
        return config;
    }

    if (!doc.is_object()) {
        warnings.emplace_back(file.string() + " is not a JSON object, so the defaults are used");
        return config;
    }
    return config_from_json(doc, warnings);
}

/// Read a configuration out of a document.
///
/// Split from load_config so the API can take a document that never came from
/// a file -- a settings screen sends a patch, it is merged over what the file
/// would say, and the result comes back through here. One reader beside the
/// one writer, so a field the file understands is a field the interface can
/// change without anybody adding it in two places.
Config config_from_json(const json& doc, std::vector<std::string>& warnings) {
    Config config;

    read_field(doc, "system_prompt", config.system_prompt, "config", warnings);
    read_field(doc, "reasoning_effort", config.reasoning_effort, "config", warnings);
    read_field(doc, "thinking", config.thinking, "config", warnings);
    none_is_no_thinking(config.reasoning_effort, config.thinking);
    keep_one_of(config.reasoning_effort, kEfforts, "config", "reasoning_effort", warnings);
    keep_one_of(config.thinking, kThinking, "config", "thinking", warnings);
    read_field(doc, "models_dir",    config.models_dir,    "config", warnings);

    if (const auto it = doc.find("defaults"); it != doc.end() && it->is_object()) {
        read_model_params(*it, config.defaults, "defaults", warnings);
    }

    config.router = config.defaults;
    config.router.model.clear();
    config.router.path.clear();
    config.router.n_ctx       = 4096;
    config.router.temperature = 0.0F;   // greedy: same prompt, same expert
    config.router.max_tokens  = 16;
    if (const auto it = doc.find("router"); it != doc.end() && it->is_object()) {
        read_model_params(*it, config.router, "router", warnings);
    }

    // The roster comes from the file when the file has one, and from the
    // built-in defaults when it does not. An "experts" key that is present but
    // empty is taken at its word: someone who deleted every seat wanted every
    // seat deleted, and silently restoring nine of them would be worse than an
    // empty expert list the UI can explain.
    if (const auto experts = doc.find("experts"); experts != doc.end()) {
        config.roster = Roster::bare();

        // An array is the format Crucible writes, because it preserves the
        // order the seats are drawn in. An object is accepted too: it is what a
        // hand-written file most naturally looks like, and it costs four lines
        // to read.
        std::vector<std::pair<ExpertId, const json*>> entries;
        if (experts->is_array()) {
            for (const json& entry : *experts) {
                if (!entry.is_object()) {
                    continue;
                }
                ExpertId id;
                read_field(entry, "id", id, "experts", warnings);
                if (id.empty()) {
                    warnings.emplace_back("experts: an entry with no \"id\" was skipped");
                    continue;
                }
                entries.emplace_back(std::move(id), &entry);
            }
        } else if (experts->is_object()) {
            for (const auto& [id, entry] : experts->items()) {
                if (entry.is_object()) {
                    entries.emplace_back(id, &entry);
                }
            }
        } else {
            warnings.emplace_back("experts: expected a list of experts, so the built-in "
                                  "ones are used");
            config.roster = Roster::bare();
        }

        for (const auto& [id, entry] : entries) {
            // What the entry leaves out is the defaults', all but the model:
            // an expert without its own file is unfilled.
            ModelParams params = config.defaults;
            params.model.clear();
            read_model_params(*entry, params, id, warnings);
            // A seat answered by a provider does not inherit the reply cap.
            // That default is sized for a graphics card, where a long reply
            // is minutes of waiting; a provider's model counts its thinking
            // against the same number and routinely spends it before the
            // answer starts. One set on the seat itself is respected.
            if (params.remote() && !entry->contains("max_tokens")) {
                params.max_tokens = -1;
            }
            // The seat's own effort, thinking and runtime, never inherited:
            // "defaults" describes how to load and sample, and has none.
            params.effort.clear();
            params.thinking.clear();
            params.runtime.clear();
            read_field(*entry, "runtime",  params.runtime,  id, warnings);
            read_field(*entry, "effort",   params.effort,   id, warnings);
            read_field(*entry, "thinking", params.thinking, id, warnings);
            none_is_no_thinking(params.effort, params.thinking);
            keep_one_of(params.effort, kEfforts, id, "effort", warnings);
            keep_one_of(params.thinking, kThinking, id, "thinking", warnings);
            config.experts[id] = std::move(params);

            Expert expert;
            if (!read_expert_identity(*entry, id, expert, warnings)) {
                continue;
            }
            std::string error;
            if (!config.roster.add(std::move(expert), error)) {
                warnings.emplace_back("experts: " + error);
            }
        }
    }

    if (const auto runtimes = doc.find("runtimes"); runtimes != doc.end() && runtimes->is_object()) {
        for (const auto& [format, runtime] : runtimes->items()) {
            if (runtime.is_string() && !runtime.get_ref<const std::string&>().empty()) {
                config.runtimes[format] = runtime.get<std::string>();
            }
        }
    }

    if (const auto gpu = doc.find("gpu"); gpu != doc.end() && gpu->is_object()) {
        read_field(*gpu, "mode",      config.gpu.mode,      "gpu", warnings);
        read_field(*gpu, "main_gpu",  config.gpu.main_gpu,  "gpu", warnings);
        read_field(*gpu, "gpu_only",  config.gpu.gpu_only,  "gpu", warnings);
        read_field(*gpu, "vram_only", config.gpu.vram_only, "gpu", warnings);
        if (const auto priority = gpu->find("priority");
            priority != gpu->end() && priority->is_array()) {
            config.gpu.priority.clear();
            for (const json& index : *priority) {
                if (index.is_number_integer()) {
                    config.gpu.priority.push_back(index.get<int>());
                }
            }
        }
    }

    if (const auto routing = doc.find("routing"); routing != doc.end() && routing->is_object()) {
        read_field(*routing, "min_confidence",       config.routing.min_confidence,
                   "routing", warnings);
        read_field(*routing, "keep_delegator_loaded", config.routing.keep_delegator_loaded,
                   "routing", warnings);
        read_field(*routing, "default_expert",       config.routing.default_expert,
                   "routing", warnings);
    }

    if (const auto tools = doc.find("tools"); tools != doc.end() && tools->is_object()) {
        read_field(*tools, "web_search",      config.tools.web_search,      "tools", warnings);
        read_field(*tools, "search_provider", config.tools.search_provider, "tools", warnings);
        read_field(*tools, "search_endpoint", config.tools.search_endpoint, "tools", warnings);
        read_field(*tools, "search_api_key",  config.tools.search_api_key,  "tools", warnings);
        read_field(*tools, "search_results",  config.tools.search_results,  "tools", warnings);
        read_field(*tools, "search_timeout",  config.tools.search_timeout,  "tools", warnings);
        read_field(*tools, "search_rounds",   config.tools.search_rounds,   "tools", warnings);
        read_field(*tools, "actions",         config.tools.actions,         "tools", warnings);
        read_field(*tools, "auto_edits",       config.tools.auto_edits,       "tools", warnings);
        read_field(*tools, "overflow",         config.tools.overflow,         "tools", warnings);
        read_field(*tools, "workshop_timeout", config.tools.workshop_timeout, "tools", warnings);
        read_field(*tools, "computer_control", config.tools.computer_control, "tools", warnings);
        if (const auto mcp = tools->find("mcp"); mcp != tools->end()) {
            config.tools.mcp = mcp_from_json(*mcp, warnings);
        }
    }

    // A "build" section, from when a message could become a build with a
    // plan and agents of its own, is read by nothing. It is passed over
    // rather than warned about, and the next save drops it.

    // Keys an older file may still carry -- animation_ms, show_experts and
    // unicode from the terminal interface, show_reasoning from before each
    // turn's thinking opened on its own -- are read by nothing. They are
    // passed over rather than warned about, and the next save drops them.
    if (const auto ui = doc.find("ui"); ui != doc.end() && ui->is_object()) {
        read_field(*ui, "check_updates", config.ui.check_updates, "ui", warnings);
        read_field(*ui, "prereleases", config.ui.prereleases, "ui", warnings);
        read_field(*ui, "runtime_updates", config.ui.runtime_updates, "ui", warnings);
        read_field(*ui, "source_dir", config.ui.source_dir, "ui", warnings);
        read_field(*ui, "font", config.ui.font, "ui", warnings);
    }

    if (const auto server = doc.find("server"); server != doc.end() && server->is_object()) {
        read_field(*server, "enabled", config.server.enabled, "server", warnings);
        read_field(*server, "model",   config.server.model,   "server", warnings);
        read_field(*server, "provider", config.server.provider, "server", warnings);
        read_field(*server, "embeddings", config.server.embeddings, "server", warnings);
        read_field(*server, "port",    config.server.port,    "server", warnings);
        read_field(*server, "network", config.server.network, "server", warnings);
        read_field(*server, "api_key", config.server.api_key, "server", warnings);
        read_field(*server, "https",   config.server.https,   "server", warnings);
        read_field(*server, "certificate", config.server.certificate, "server", warnings);
        read_field(*server, "certificate_key", config.server.certificate_key, "server", warnings);
        if (config.server.port < 1 || config.server.port > 65535) {
            warnings.emplace_back("server.port: " + std::to_string(config.server.port)
                                  + " is outside 1..65535 (keeping the default)");
            config.server.port = ServerConfig::kDefaultPort;
        }
    }

    if (const auto providers = doc.find("providers");
        providers != doc.end() && providers->is_array()) {
        for (const json& entry : *providers) {
            if (!entry.is_object()) {
                continue;
            }
            Provider provider;
            read_field(entry, "id",       provider.id,       "providers", warnings);
            read_field(entry, "name",     provider.name,     "providers", warnings);
            read_field(entry, "kind",     provider.kind,     "providers", warnings);
            read_field(entry, "base_url", provider.base_url, "providers", warnings);
            read_field(entry, "api_key",  provider.api_key,  "providers", warnings);
            read_field(entry, "models",   provider.models,   "providers", warnings);
            if (provider.id.empty()) {
                provider.id = provider_id_from_name(provider.name);
            }
            if (provider.id.empty()) {
                warnings.emplace_back("providers: an entry with no \"id\" was skipped");
                continue;
            }
            if (provider.kind != "anthropic" && provider.kind != "openai") {
                warnings.emplace_back("providers." + provider.id + ": unknown kind \""
                                      + provider.kind + "\", treated as openai");
                provider.kind = "openai";
            }
            if (config.provider(provider.id) != nullptr) {
                warnings.emplace_back("providers: \"" + provider.id
                                      + "\" is listed twice, and the second was skipped");
                continue;
            }
            config.providers.push_back(std::move(provider));
        }
    }

    // Resolve every reference once, here, so nothing downstream has to think
    // about the models directory, `~`, or relative paths.
    config.resolve_models();

    // Warn about files that are not there, but keep them configured: the user
    // may be mid-download, or about to point the models directory elsewhere.
    const auto check = [&](const ModelParams& params, std::string_view label) {
        if (params.model.empty()) {
            return;
        }
        if (params.remote()) {
            // Nothing on disk to look for; what can be wrong is the name.
            if (config.provider(params.provider) == nullptr) {
                warnings.emplace_back(std::string(label) + ": no provider called \""
                                      + params.provider + "\"");
            }
            return;
        }
        std::error_code ec;
        if (!std::filesystem::exists(params.path, ec)) {
            warnings.emplace_back(std::string(label) + ": model not found at " + params.path);
        }
    };
    // The delegator scores every seat against the prompt by reading the
    // model's own probabilities, which no chat API hands out. It stays local.
    if (config.router.remote()) {
        warnings.emplace_back("router: the delegator has to be a model on this machine, "
                              "so its provider was ignored");
        config.router.provider.clear();
    }
    check(config.router, "router");
    for (const Expert& seat : config.roster.experts()) {
        check(config.expert(seat.id), seat.id);
    }

    return config;
}

Config load_config(std::vector<std::string>& warnings) {
    return load_config(paths::config_file(), warnings);
}

}  // namespace crucible
