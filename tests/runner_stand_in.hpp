// SPDX-License-Identifier: MIT
//
// Putting stand_in_runtime.cpp where a runtime would be: what the tests of
// the runtimes, and of the chat on one, both do.
#pragma once

#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

#include <nlohmann/json.hpp>

#include "crucible/runner/installs.hpp"
#include "test_helpers.hpp"

/// "smallm", or "smallm.exe".
inline std::string program_name(const std::string& name) {
#if defined(_WIN32)
    return name + ".exe";
#else
    return name;
#endif
}

/// The stand-in as `to`, under that name.
inline bool copy_stand_in(const std::filesystem::path& to) {
    std::error_code ec;
    std::filesystem::create_directories(to.parent_path(), ec);
    std::filesystem::copy_file(CRUCIBLE_STAND_IN, to, std::filesystem::copy_options::overwrite_existing, ec);
    return !ec;
}

/// It as `version` of SmaLLM, or of the runtime called `id`, the way an
/// install leaves one. A `broken` one starts nothing.
inline std::filesystem::path bring_stand_in(const std::string& version, bool broken = false,
                                            const std::string& id = "smallm") {
    const std::filesystem::path folder = runner::folder_of(id) / version;
    CHECK(copy_stand_in(folder / program_name(id)));
    if (broken) {
        std::ofstream(folder / "broken") << "\n";
    }
    std::ofstream(folder / "installed.json", std::ios::binary)
        << nlohmann::json{{"version", version}, {"program", program_name(id)}, {"bytes", 1000}}.dump();
    std::ofstream(runner::folder_of(id) / "active", std::ios::binary) << version << '\n';
    return folder;
}

/// A model for it: see stand_in_runtime.cpp for what may be in `does`. One
/// with a chat template has a GGUF's header, for the template to be read from,
/// and what it does on the line after that.
inline std::filesystem::path stand_in_model(const std::filesystem::path& file, const nlohmann::json& does,
                                            const std::string& chat_template = {}) {
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    if (chat_template.empty()) {
        std::ofstream(file, std::ios::binary) << "GGUF" << does.dump();
        return file;
    }
    gguf_context* header = gguf_init_empty();
    gguf_set_val_str(header, "tokenizer.chat_template", chat_template.c_str());
    CHECK(gguf_write_to_file(header, file.string().c_str(), /*only_meta=*/true));
    gguf_free(header);
    std::ofstream(file, std::ios::binary | std::ios::app) << '\n' << does.dump();
    return file;
}

/// How Qwen's writes tools and calls to them, in short.
inline constexpr const char* kToolTemplate = R"({%- if tools %}{{- '<|im_start|>system\n# Tools\n<tools>' }}
{%- for tool in tools %}{{- '\n' + (tool | tojson) }}{%- endfor %}{{- '\n</tools><|im_end|>\n' }}{%- endif %}
{%- for message in messages %}{{- '<|im_start|>' + message.role + '\n' }}{%- if message.content %}{{- message.content }}{%- endif %}
{%- for call in message.tool_calls or [] %}
{{- '\n<tool_call>\n{"name": "' + call.function.name + '", "arguments": ' + (call.function.arguments | tojson) + '}\n</tool_call>' }}
{%- endfor %}{{- '<|im_end|>\n' }}{%- endfor %}
{%- if add_generation_prompt %}{{- '<|im_start|>assistant\n' }}{%- endif %})";

/// One in the manner of Llama 3's, whose calls have no mark. The tools stand in
/// the first question unless the template is told otherwise.
inline constexpr const char* kBareToolTemplate = R"({%- if not tools_in_user_message is defined %}{%- set tools_in_user_message = true %}{%- endif %}
{%- if not tools is defined %}{%- set tools = none %}{%- endif %}
{%- for message in messages %}{{- '<|start_header_id|>' + message.role + '<|end_header_id|>\n\n' }}
{%- if tools and loop.first == (not tools_in_user_message) and (loop.first or loop.index == 2) %}
{{- 'Respond in the format {"name": function name, "parameters": dictionary of argument name and its value}. Do not use variables.\n\n' }}
{%- for tool in tools %}{{- (tool | tojson) + '\n\n' }}{%- endfor %}{%- endif %}
{%- if message.tool_calls %}{%- set call = message.tool_calls[0].function %}
{{- '{"name": "' + call.name + '", "parameters": ' + (call.arguments | tojson) + '}' }}
{%- else %}{{- message.content }}{%- endif %}{{- '<|eot_id|>' }}{%- endfor %}
{%- if add_generation_prompt %}{{- '<|start_header_id|>assistant<|end_header_id|>\n\n' }}{%- endif %})";

/// One in the manner of the older of LFM2.5's: it lists the tools, and says
/// nothing of the calls that were made to them.
inline constexpr const char* kCallsLeftOutTemplate = R"({%- set ns = namespace(system='') %}
{%- if messages[0].role == 'system' %}{%- set ns.system = messages[0].content %}{%- set messages = messages[1:] %}{%- endif %}
{%- if tools %}{%- set ns.system = ns.system + '\nList of tools: [' %}
{%- for tool in tools %}{%- set ns.system = ns.system + (tool | tojson) %}{%- if not loop.last %}{%- set ns.system = ns.system + ', ' %}{%- endif %}{%- endfor %}
{%- set ns.system = ns.system + ']' %}{%- endif %}
{%- if ns.system %}{{- '<|im_start|>system\n' + ns.system + '<|im_end|>\n' }}{%- endif %}
{%- for message in messages %}{{- '<|im_start|>' + message.role + '\n' }}
{%- set content = message.content %}{%- if content is not string %}{%- set content = content | tojson %}{%- endif %}
{{- content + '<|im_end|>\n' }}{%- endfor %}
{%- if add_generation_prompt %}{{- '<|im_start|>assistant\n' }}{%- endif %})";

/// What it kept beside a model: a line for every start and every question.
inline std::vector<nlohmann::json> stand_in_log(const std::filesystem::path& model) {
    std::vector<nlohmann::json> out;
    std::ifstream               in(model.parent_path() / "started.jsonl", std::ios::binary);
    for (std::string line; std::getline(in, line);) {
        if (nlohmann::json one = nlohmann::json::parse(line, nullptr, /*allow_exceptions=*/false); one.is_object()) {
            out.push_back(std::move(one));
        }
    }
    return out;
}

/// How often it was started on that model.
inline std::size_t stand_in_starts(const std::filesystem::path& model) {
    std::size_t starts = 0;
    for (const nlohmann::json& one : stand_in_log(model)) {
        starts += one.contains("args") ? 1 : 0;
    }
    return starts;
}
