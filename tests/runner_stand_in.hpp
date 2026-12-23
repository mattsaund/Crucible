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

/// A model for it: see stand_in_runtime.cpp for what may be in `does`.
inline std::filesystem::path stand_in_model(const std::filesystem::path& file, const nlohmann::json& does) {
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    std::ofstream(file, std::ios::binary) << "GGUF" << does.dump();
    return file;
}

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
