// SPDX-License-Identifier: MIT
//
// The runtimes there are to choose from: what is here and what is newest,
// fetching one, updating it, deleting it, and which of them runs what. See
// runner/catalog.hpp.
//
// llama.cpp and MLX are listed with the rest, so that whoever asks can choose
// among all of them, and are updated through methods of their own
// (methods_install.cpp).
#include "methods.hpp"

#include <algorithm>

#include "crucible/lab/mlx_runtime.hpp"
#include "crucible/runner/installs.hpp"
#include "crucible/runner/server.hpp"
#include "crucible/runtime/llama_versions.hpp"

namespace crucible::api {
namespace {

json formats_of(const runner::Runner& one) {
    json out = json::array();
    for (const runner::Format format : one.reads) {
        out.push_back(std::string(runner::format_id(format)));
    }
    return out;
}

/// The formats `id` is what runs, as things are now.
json runs_of(std::string_view id, const Config& config) {
    json out = json::array();
    for (const runner::Format format : runner::formats()) {
        const std::string     name(runner::format_id(format));
        const auto            chosen = config.runtimes.find(name);
        const runner::Runner* runs =
            runner::choose(format, {}, chosen != config.runtimes.end() ? chosen->second : std::string());
        if (runs != nullptr && runs->id == id && runner::unavailable(*runs).empty()) {
            out.push_back(name);
        }
    }
    return out;
}

json listing(const Scene& scene) {
    json rows = json::array();
    for (const runner::Runner& one : runner::catalog()) {
        // What it is good for, and what may be a surprise on this machine.
        const std::string where = runner::surprise_here(one);
        const std::string about = std::string(one.about) + (where.empty() ? "" : ", ") + where;
        json row{{"id", one.id},       {"name", one.name},     {"about", about}, {"page", one.page},
                 {"terms", one.terms}, {"formats", formats_of(one)}, {"runs", runs_of(one.id, scene.config)}};
        if (one.source == runner::Source::BuiltIn) {
            row["built_in"]  = true;
            row["installed"] = llama_versions::running_tag();
        } else if (one.source == runner::Source::Trainer) {
            const std::string why = one.needs(runner::machine_here());
            row["built_in"]       = true;
            row["needs"]          = why;
            row["installed"]      = why.empty() ? lab::mlx::versions().mlx_lm : std::string();
        } else {
            const runner::Status now = runner::status(one);
            row["needs"]      = now.needs;
            row["installed"]  = now.installed;
            row["bytes"]      = now.bytes;
            row["latest"]     = now.latest;
            row["download"]   = now.download;
            row["update"]     = now.update;
            row["refused"]    = now.refused;
            row["checked_at"] = now.checked_at;
            row["waiting"]    = now.waiting;
            row["working"]    = now.working;
            row["removing"]   = now.removing;
            row["said"]       = now.said;
            row["part"]       = now.part;
            row["error"]      = now.error;
        }
        rows.push_back(std::move(row));
    }
    json formats = json::array();
    for (const runner::Format format : runner::formats()) {
        if (runner::any_reads(format)) {
            const std::string id(runner::format_id(format));
            const auto        chosen = scene.config.runtimes.find(id);
            formats.push_back(json{{"id", id},
                                   {"name", runner::format_name(format)},
                                   {"runtime", chosen != scene.config.runtimes.end() ? chosen->second : ""}});
        }
    }
    return json{{"runners", std::move(rows)}, {"formats", std::move(formats)}, {"checking", runner::checking()}};
}

Reply runners_list(const json&, const Scene& scene) { return good(listing(scene)); }

/// Ask what is newest: of `ids`, or of every one that runs here. A lookup: it
/// waits on the network.
Reply runners_check(const json& params, const Scene& scene) {
    std::vector<std::string> ids;
    if (const auto named = params.find("ids"); named != params.end() && named->is_array()) {
        for (const json& id : *named) {
            if (id.is_string()) {
                ids.push_back(id.get<std::string>());
            }
        }
    }
    if (ids.empty()) {
        for (const runner::Status& one : runner::statuses()) {
            if (one.needs.empty()) {
                ids.emplace_back(one.runner->id);
            }
        }
    }
    runner::check(ids);
    return good(listing(scene));
}

/// Install one, or update it: the newest version either way.
Reply runners_install(const json& params, Host&) {
    std::string error;
    return runner::start_install(params.value("id", std::string{}), error) ? good() : bad(error);
}

Reply runners_cancel(const json& params, Host&) {
    runner::cancel(params.value("id", std::string{}));
    return good();
}

/// Delete one. The engine does it, once no answer is being written on it.
Reply runners_remove(const json& params, Host& host) {
    const std::string     id  = params.value("id", std::string{});
    const runner::Runner* one = runner::find(id);
    if (one == nullptr || !runner::installed(id)) {
        return bad("there is no runtime called \"" + id + "\" here");
    }
    if (runner::status(*one).working) {
        return bad(std::string(one->name) + " is being installed");
    }
    if (Engine* engine = host.engine()) {
        engine->remove_runner(id);
        return good();
    }
    std::string error;
    return runner::remove(id, error) ? good() : bad(error);
}

/// Run every model of a format on one, or, with none named, on the usual one
/// again. An expert with a runtime of its own keeps it.
Reply runners_use(const json& params, Host& host) {
    const std::string    format = params.value("format", std::string{});
    const std::string    id     = params.value("id", std::string{});
    const runner::Format known  = runner::format_from_id(format);
    if (known == runner::Format::None) {
        return bad("no such format: \"" + format + "\"");
    }
    if (!id.empty()) {
        const runner::Runner* one = runner::find(id);
        if (one == nullptr || !one->reads_format(known)) {
            return bad("\"" + id + "\" does not run " + std::string(runner::format_name(known)) + " models");
        }
        if (const std::string why = runner::unavailable(*one); !why.empty()) {
            return bad(why);
        }
    }
    Config edited = host.config();
    if (id.empty()) {
        edited.runtimes.erase(format);
    } else {
        edited.runtimes[format] = id;
    }
    const std::string refused = host.apply_config(std::move(edited));
    return refused.empty() ? good() : bad(refused);
}

/// Run one expert's model on a runtime of its own choice, or, with none
/// named, on its format's.
Reply expert_runtime(const json& params, Host& host) {
    const std::string id      = params.value("id", std::string{});
    const std::string runtime = params.value("runtime", std::string{});
    Config            edited  = host.config();
    if (!edited.roster.find(id)) {
        return bad("there is no expert called \"" + id + "\"");
    }
    ModelParams seated = edited.experts.count(id) != 0 ? edited.experts[id] : edited.defaults;
    if (!runtime.empty()) {
        const runner::Runner* one = runner::find(runtime);
        if (one == nullptr) {
            return bad("there is no runtime called \"" + runtime + "\"");
        }
        if (const runner::Format format = runner::format_of(seated.path); !one->reads_format(format)) {
            return bad(std::string(one->name) + " does not run "
                       + (format == runner::Format::None ? std::string("that model")
                                                         : std::string(runner::format_name(format)) + " models"));
        }
        std::string why = runner::unavailable(*one);
        why             = why.empty() ? runner::refusal(*one, runner::quant_method(seated.path)) : why;
        if (!why.empty()) {
            return bad(why);
        }
    }
    seated.runtime     = runtime;
    edited.experts[id] = seated;
    const std::string refused = host.apply_config(std::move(edited));
    return refused.empty() ? good() : bad(refused);
}

}  // namespace

void runner_methods(std::vector<Method>& table) {
    table.push_back({"runners.list",    runners_list, nullptr});
    table.push_back({"runners.check",   runners_check, nullptr});
    table.push_back({"runners.install", nullptr, runners_install});
    table.push_back({"runners.cancel",  nullptr, runners_cancel});
    table.push_back({"runners.remove",  nullptr, runners_remove});
    table.push_back({"runners.use",     nullptr, runners_use});
    table.push_back({"expert.runtime",  nullptr, expert_runtime});
}

}  // namespace crucible::api
