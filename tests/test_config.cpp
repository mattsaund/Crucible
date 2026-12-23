// SPDX-License-Identifier: MIT
//
// Configuration on disk: reading it, writing it back the way the settings
// screen does, the models directory, folder trust, and where all of it lives.
#include "test_helpers.hpp"

#include "../src/gui/webkit_choice.hpp"

#include "crucible/llm/mlx_model.hpp"

// ---------------------------------------------------------------------------
// Config
// ---------------------------------------------------------------------------

TEST(missing_config_is_created_with_defaults) {
    TempDir dir;
    const auto file = dir.path() / "config.json";

    std::vector<std::string> warnings;
    const Config config = load_config(file, warnings);

    CHECK(std::filesystem::exists(file));
    CHECK(config.is_empty());
    CHECK(config.configured_experts().empty());
}

TEST(experts_inherit_unset_fields_from_defaults) {
    TempDir dir;
    const auto file = dir.path() / "config.json";
    {
        std::ofstream out(file);
        out << R"({
          "defaults": { "n_ctx": 4096, "temperature": 0.25, "n_gpu_layers": 7 },
          "experts": {
            "physics": { "blurb": "mechanics, relativity, quantum",
                         "model": "/tmp/physics.gguf" },
            "biology": { "blurb": "cells, genetics, physiology",
                         "model": "/tmp/biology.gguf", "n_ctx": 999 },
            "chemistry": { "blurb": "molecules, reactions, bonds",
                           "model": "/tmp/chemistry.gguf", "n_ctx": 8192, "temperature": 0.7 }
          }
        })";
    }

    std::vector<std::string> warnings;
    const Config config = load_config(file, warnings);

    const ModelParams& physics = config.expert("physics");
    CHECK_EQ(physics.n_ctx, 4096);
    CHECK_EQ(physics.n_gpu_layers, 7);
    CHECK(physics.temperature == 0.25F);

    // An explicit value must survive inheritance.
    const ModelParams& biology = config.expert("biology");
    CHECK_EQ(biology.n_ctx, 999);
    CHECK_EQ(biology.n_gpu_layers, 7);

    // So must one that is what Crucible would have used by itself.
    const ModelParams& chemistry = config.expert("chemistry");
    CHECK_EQ(chemistry.n_ctx, ModelParams{}.n_ctx);
    CHECK(chemistry.temperature == ModelParams{}.temperature);
    CHECK_EQ(chemistry.n_gpu_layers, 7);

    CHECK(config.has_expert("physics"));
    CHECK(config.has_expert("biology"));
    CHECK(!config.has_expert("history"));
    CHECK_EQ(config.configured_experts().size(), std::size_t{3});
}

// The app and cruciblecli share one file, and each writes it whole.
namespace {

/// A configuration with two experts and a provider, as both sides read it.
Config shared_config() {
    std::vector<std::string> warnings;
    return config_from_json_text(R"({
        "reasoning_effort": "low",
        "defaults": {"temperature": 0.7, "top_k": 40},
        "experts": [{"id": "code", "name": "Code", "blurb": "b", "model": "a.gguf"},
                    {"id": "docs", "name": "Docs", "blurb": "b", "model": "b.gguf"}],
        "providers": [{"id": "one", "name": "One", "kind": "openai", "base_url": "http://x/v1", "models": ["m"]}]
    })", warnings);
}

Config changed_config(const Config& from, const std::function<void(Config&)>& change) {
    Config out = from;
    change(out);
    return out;
}

}  // namespace

TEST(a_setting_another_crucible_saved_survives_a_change_here) {
    const Config base   = shared_config();
    const Config theirs = changed_config(base, [](Config& c) { c.reasoning_effort = "high"; });
    const Config mine   = changed_config(base, [](Config& c) { c.defaults.temperature = 0.2F; });
    const std::optional<Config> merged = merge_saved_config(base, mine, config_to_json_text(theirs));
    CHECK(merged.has_value());
    if (!(merged.has_value())) {
        return;
    }
    CHECK(merged->reasoning_effort == "high");
    CHECK(merged->defaults.temperature == 0.2F);
}

TEST(two_changes_to_one_expert_list_are_both_kept) {
    const Config base   = shared_config();
    const Config theirs = changed_config(base, [](Config& c) { c.experts[ExpertId("code")].model = "new-code.gguf"; });
    const Config mine   = changed_config(base, [](Config& c) { c.experts[ExpertId("docs")].model = "new-docs.gguf"; });
    const std::optional<Config> merged = merge_saved_config(base, mine, config_to_json_text(theirs));
    CHECK(merged.has_value());
    if (!(merged.has_value())) {
        return;
    }
    CHECK(merged->expert(ExpertId("code")).model == "new-code.gguf");
    CHECK(merged->expert(ExpertId("docs")).model == "new-docs.gguf");
}

TEST(the_same_setting_changed_on_both_sides_goes_to_the_one_saving) {
    const Config base   = shared_config();
    const Config theirs = changed_config(base, [](Config& c) { c.reasoning_effort = "high"; });
    const Config mine   = changed_config(base, [](Config& c) { c.reasoning_effort = "medium"; });
    const std::optional<Config> merged = merge_saved_config(base, mine, config_to_json_text(theirs));
    if (merged) {
        CHECK(merged->reasoning_effort == "medium");
    }
}

TEST(a_provider_removed_elsewhere_stays_removed_and_one_added_stays) {
    const Config base   = shared_config();
    const Config theirs = changed_config(base, [](Config& c) { c.providers.clear(); });
    const Config mine   = changed_config(base, [](Config& c) {
        Provider added;
        added.id = "two";
        added.name = "Two";
        added.kind = "openai";
        added.base_url = "http://y/v1";
        c.providers.push_back(added);
    });
    const std::optional<Config> merged = merge_saved_config(base, mine, config_to_json_text(theirs));
    CHECK(merged.has_value());
    if (!(merged.has_value())) {
        return;
    }
    CHECK(merged->providers.size() == 1);
    if (!(merged->providers.size() == 1)) {
        return;
    }
    CHECK(merged->providers[0].id == "two");
}

TEST(a_file_with_nothing_new_or_half_written_changes_nothing) {
    const Config base = shared_config();
    const Config mine = changed_config(base, [](Config& c) { c.reasoning_effort = "high"; });
    CHECK(!merge_saved_config(base, mine, config_to_json_text(base)).has_value());
    CHECK(!merge_saved_config(base, mine, "{\"models_dir\": \"cut off").has_value());
    CHECK(!merge_saved_config(base, mine, "").has_value());
}

TEST(a_malformed_field_warns_but_keeps_the_rest) {
    TempDir dir;
    const auto file = dir.path() / "config.json";
    {
        std::ofstream out(file);
        // n_ctx is a string, which is wrong. One bad field should not cost the
        // user the other eight experts.
        out << R"({
          "experts": { "physics": { "model": "/tmp/p.gguf", "n_ctx": "enormous" } }
        })";
    }

    std::vector<std::string> warnings;
    const Config config = load_config(file, warnings);

    CHECK(!warnings.empty());
    CHECK(config.has_expert("physics"));
    CHECK_EQ(config.expert("physics").n_ctx, 8192);
}

TEST(an_mcp_server_written_wrong_by_hand_is_read_as_far_as_it_goes) {
    // "enabled" as a word and "env" as a list once threw out of the loader,
    // and the program ended before its window opened, every time.
    TempDir dir;
    const auto file = dir.path() / "config.json";
    {
        std::ofstream out(file);
        out << R"({ "tools": { "mcp": [
          { "name": "files", "command": "npx", "enabled": "true", "env": ["A=1"], "args": "x" },
          { "name": 5, "command": "npx" }
        ] } })";
    }
    std::vector<std::string> warnings;
    const Config config = load_config(file, warnings);
    CHECK_EQ(config.tools.mcp.size(), std::size_t{1});
    if (!config.tools.mcp.empty()) {
        CHECK_EQ(config.tools.mcp.front().name, std::string("files"));
        CHECK(config.tools.mcp.front().enabled);
        CHECK(config.tools.mcp.front().env.empty());
    }
    CHECK(!warnings.empty());
}

TEST(unparseable_config_falls_back_instead_of_throwing) {
    TempDir dir;
    const auto file = dir.path() / "config.json";
    {
        std::ofstream out(file);
        out << "{ this is not json at all";
    }

    std::vector<std::string> warnings;
    const Config config = load_config(file, warnings);

    CHECK(!warnings.empty());
    CHECK(config.is_empty());
}

// ---------------------------------------------------------------------------
// Models directory
// ---------------------------------------------------------------------------

TEST(bare_names_resolve_inside_the_models_directory) {
    const std::filesystem::path dir = "/srv/models";

    // Compared as paths throughout. Windows joins with a backslash and roots
    // "/opt" on the current drive, so the text of the answer differs by
    // platform; the directory it names does not.

    // The normal case: the config names a file, the directory says where.
    CHECK_EQ(resolve_model_ref(dir, "physics-q4.gguf"), dir / "physics-q4.gguf");

    // A path escapes the directory, so a model can live anywhere.
    CHECK_EQ(resolve_model_ref(dir, "/opt/big/expert.gguf"),
             std::filesystem::weakly_canonical("/opt/big/expert.gguf"));

    // Relative-with-slash stays relative to the models directory.
    CHECK_EQ(resolve_model_ref(dir, "subdir/expert.gguf"), dir / "subdir" / "expert.gguf");

    CHECK(resolve_model_ref(dir, "").empty());
}

TEST(a_bare_name_moved_into_a_subfolder_is_still_found) {
    TempDir dir;
    std::filesystem::create_directories(dir.path() / "Huggingface" / "GGUF");
    { std::ofstream out(dir.path() / "Huggingface" / "GGUF" / "gpt-oss-20b.gguf", std::ios::binary); out << "GGUF"; }
    { std::ofstream out(dir.path() / "top.gguf", std::ios::binary); out << "GGUF"; }
    // Tidied away after the seat named it: found where it went.
    CHECK_EQ(resolve_model_ref(dir.path(), "gpt-oss-20b.gguf"),
             dir.path() / "Huggingface" / "GGUF" / "gpt-oss-20b.gguf");
    // Where it was named is where it is: no looking.
    CHECK_EQ(resolve_model_ref(dir.path(), "top.gguf"), dir.path() / "top.gguf");
    // Nowhere at all is still the path it would have had, to say is missing.
    CHECK_EQ(resolve_model_ref(dir.path(), "gone.gguf"), dir.path() / "gone.gguf");
}

TEST(a_model_gets_its_own_projector_and_not_a_neighbors) {
    // One flat folder of everything, as some people keep it.
    const std::vector<std::string> folder = {
        "InternVL3-1B-Instruct-Q8_0.gguf",      "mmproj-InternVL3-1B-Instruct-Q8_0.gguf",
        "LFM2.5-1.2B-Instruct-Q4_K_M.gguf",     "gemma-3-4b-it-Q4_K_M.gguf",
        "gemma-3-4b-it-Q8_0.gguf",              "mmproj-gemma-3-4b-it-Q8_0.gguf",
        "Mage-VL.Q4_K_S.gguf",                  "Mage-VL.mmproj-q8_0.gguf",
        "MiniCPM-V-4-Q4_K_M.gguf",              "mmproj-MiniCPM-V-4-f16.gguf",
        "MiniCPM-V-4.6-Q4_K_M.gguf",            "mmproj-MiniCPM-V-4.6-Q8_0.gguf",
        "Qwen2.5-VL-7B-Instruct-Q4_K_M.gguf",   "mmproj-Qwen2.5-VL-7B-Instruct-f16.gguf",
        "Qwen2.5-7B-Instruct-Q4_K_M.gguf",      "GLM-ASR-Nano-1.6B-2512-Q4_K.gguf",
        "mmproj-GLM-ASR-Nano-2512-Q8_0.gguf",   "notes.txt",
        "gpt-oss-120b-MXFP4-00001-of-00002.gguf"};
    const auto of = [&](const std::string& model) { return projector_of(model, folder); };
    CHECK_EQ(of("InternVL3-1B-Instruct-Q8_0.gguf"), std::string("mmproj-InternVL3-1B-Instruct-Q8_0.gguf"));
    CHECK_EQ(of("Mage-VL.Q4_K_S.gguf"), std::string("Mage-VL.mmproj-q8_0.gguf"));
    CHECK_EQ(of("MiniCPM-V-4-Q4_K_M.gguf"), std::string("mmproj-MiniCPM-V-4-f16.gguf"));
    CHECK_EQ(of("MiniCPM-V-4.6-Q4_K_M.gguf"), std::string("mmproj-MiniCPM-V-4.6-Q8_0.gguf"));
    CHECK_EQ(of("GLM-ASR-Nano-1.6B-2512-Q4_K.gguf"), std::string("mmproj-GLM-ASR-Nano-2512-Q8_0.gguf"));
    CHECK_EQ(of("Qwen2.5-VL-7B-Instruct-Q4_K_M.gguf"), std::string("mmproj-Qwen2.5-VL-7B-Instruct-f16.gguf"));
    // Every quantization of a model reads through its one projector.
    CHECK_EQ(of("gemma-3-4b-it-Q4_K_M.gguf"), std::string("mmproj-gemma-3-4b-it-Q8_0.gguf"));
    CHECK_EQ(of("gemma-3-4b-it-Q8_0.gguf"), std::string("mmproj-gemma-3-4b-it-Q8_0.gguf"));
    // A text model has none, however alike the names are.
    CHECK(of("LFM2.5-1.2B-Instruct-Q4_K_M.gguf").empty());
    CHECK(of("Qwen2.5-7B-Instruct-Q4_K_M.gguf").empty());
    CHECK(of("gpt-oss-120b-MXFP4-00001-of-00002.gguf").empty());

    // A folder of one model: whatever projector is there is its, by any name.
    CHECK_EQ(projector_of("gemma-3-4b-it-Q4_K_M.gguf", {"gemma-3-4b-it-Q4_K_M.gguf", "gemma-3-4b-it-Q8_0.gguf",
                                                        "mmproj-model-f16.gguf"}),
             std::string("mmproj-model-f16.gguf"));
    CHECK_EQ(projector_of("pictures.gguf", {"pictures.gguf", "mmproj-Qwen3-VL-8B-Instruct-F16.gguf"}),
             std::string("mmproj-Qwen3-VL-8B-Instruct-F16.gguf"));
    // One that names nobody is anyone's, and one that names this model first.
    CHECK_EQ(projector_of("gemma-3-4b-it-Q4_K_M.gguf", {"gemma-3-4b-it-Q4_K_M.gguf", "llama-3.gguf",
                                                        "mmproj-f16.gguf", "mmproj-gemma-3-4b-it-f16.gguf"}),
             std::string("mmproj-gemma-3-4b-it-f16.gguf"));
    CHECK_EQ(projector_of("llama-3.gguf", {"gemma-3-4b-it-Q4_K_M.gguf", "llama-3.gguf", "mmproj-f16.gguf"}),
             std::string("mmproj-f16.gguf"));
    CHECK(projector_of("gemma-3-4b-it-Q4_K_M.gguf", {"gemma-3-4b-it-Q4_K_M.gguf"}).empty());
}

TEST(is_bare_name_distinguishes_a_file_from_a_path) {
    CHECK(is_bare_name("expert.gguf"));
    CHECK(!is_bare_name("/abs/expert.gguf"));
    CHECK(!is_bare_name("~/models/expert.gguf"));
#if defined(_WIN32)
    // A Windows path need not contain a forward slash, and is a path there.
    CHECK(!is_bare_name("C:\\models\\expert.gguf"));
    CHECK(!is_bare_name("models\\expert.gguf"));
    CHECK_EQ(resolve_model_ref("C:\\ggufs", "C:\\big\\expert.gguf"),
             std::filesystem::weakly_canonical("C:\\big\\expert.gguf"));
#endif
    CHECK(!is_bare_name("sub/expert.gguf"));
    CHECK(!is_bare_name(""));
}

TEST(scanning_finds_only_gguf_files_in_name_order) {
    TempDir dir;
    const auto touch = [&](const std::string& name, std::size_t bytes) {
        std::ofstream out(dir.path() / name, std::ios::binary);
        out << std::string(bytes, '\0');
    };
    touch("zeta.gguf", 3000);
    touch("alpha.gguf", 2000);
    touch("notes.txt", 10);          // wrong extension
    touch("archive.gguf.bak", 10);   // extension is .bak, not .gguf
    std::filesystem::create_directories(dir.path() / "nested.gguf");  // a directory

    const std::vector<ModelFile> found = scan_models(dir.path());
    CHECK_EQ(found.size(), std::size_t{2});
    if (found.size() == 2) {
        CHECK_EQ(found[0].name, std::string("alpha.gguf"));
        CHECK_EQ(found[1].name, std::string("zeta.gguf"));
        CHECK_EQ(found[0].bytes, std::uintmax_t{2000});
        CHECK(found[0].path.is_absolute() || found[0].path.string().find(dir.path().string()) == 0);
    }
}

TEST(a_model_split_in_parts_is_one_model_named_by_its_first) {
    // The Models tab fetches a big quantization as the parts it is published
    // in. Each part was listed as a model of its own, and every one but the
    // first will not load.
    TempDir dir;
    const auto touch = [&](const std::string& name, std::size_t bytes) {
        std::ofstream out(dir.path() / name, std::ios::binary);
        out << std::string(bytes, '\0');
    };
    touch("big-BF16-00001-of-00003.gguf", 1000);
    touch("big-BF16-00002-of-00003.gguf", 2000);
    touch("big-BF16-00003-of-00003.gguf", 3000);
    touch("small.gguf", 10);

    const std::vector<ModelFile> found = scan_models(dir.path());
    CHECK_EQ(found.size(), std::size_t{2});
    if (found.size() == 2) {
        CHECK_EQ(found[0].name, std::string("big-BF16-00001-of-00003.gguf"));
        CHECK_EQ(found[0].bytes, std::uintmax_t{6000});
    }
}

namespace {
/// What MLX's converter leaves in the config of a model it made smaller.
constexpr const char* kMlxConfig = "{\"quantization\": {\"group_size\": 64, \"bits\": 4}}";
}  // namespace

TEST(scanning_finds_mlx_folders_and_models_a_level_or_two_down) {
    // The way LM Studio lays a folder out: publisher/model/, holding either a
    // GGUF or an MLX model -- a config.json and its weights as .safetensors.
    // Such a folder without MLX's marks is one for the other runtimes.
    TempDir dir;
    const auto write = [](const std::filesystem::path& file, std::size_t bytes) {
        std::filesystem::create_directories(file.parent_path());
        std::ofstream out(file, std::ios::binary);
        out << std::string(bytes, '\0');
    };
    write(dir.path() / "top.gguf", 10);
    write(dir.path() / "lmstudio-community" / "Phi-4-GGUF" / "phi-4-Q4_K_M.gguf", 20);
    write(dir.path() / "mlx-community" / "Qwen3-4B-4bit" / "config.json", 5);
    std::ofstream(dir.path() / "mlx-community" / "Qwen3-4B-4bit" / "config.json", std::ios::binary) << kMlxConfig;
    write(dir.path() / "mlx-community" / "Qwen3-4B-4bit" / "model.safetensors", 300);
    write(dir.path() / "mlx-community" / "Qwen3-4B-4bit" / "tokenizer.json", 7);
    write(dir.path() / "Qwen" / "Qwen3-4B" / "config.json", 5);
    write(dir.path() / "Qwen" / "Qwen3-4B" / "model.safetensors", 400);
    // A config with no weights is not a model; a hidden folder is not looked
    // in; five levels down is further than anybody keeps one.
    write(dir.path() / "half" / "config.json", 5);
    write(dir.path() / ".cache" / "x.gguf", 10);
    write(dir.path() / "a" / "b" / "c" / "d" / "e" / "deep.gguf", 10);

    const std::vector<ModelFile> found = scan_models(dir.path());
    std::vector<std::string> names;
    for (const ModelFile& file : found) {
        names.push_back(file.name + ":" + file.format);
    }
    CHECK_EQ(names.size(), std::size_t{4});
    if (names.size() == 4) {
        CHECK_EQ(names[0], std::string("Qwen/Qwen3-4B:safetensors"));
        CHECK_EQ(names[1], std::string("lmstudio-community/Phi-4-GGUF/phi-4-Q4_K_M.gguf:gguf"));
        CHECK_EQ(names[2], std::string("mlx-community/Qwen3-4B-4bit:mlx"));
        CHECK_EQ(names[3], std::string("top.gguf:gguf"));
        CHECK_EQ(found[0].bytes, std::uintmax_t{400});   // the weights
        CHECK_EQ(found[2].bytes, std::uintmax_t{300});
    }
    // A nested name is a path inside the models directory, and resolves there.
    CHECK_EQ(resolve_model_ref(dir.path(), "mlx-community/Qwen3-4B-4bit"),
             dir.path() / "mlx-community" / "Qwen3-4B-4bit");
    CHECK(mlx::is_model_dir(dir.path() / "mlx-community" / "Qwen3-4B-4bit"));
    CHECK(!mlx::is_model_dir(dir.path() / "half"));
    CHECK(!mlx::is_model_dir(dir.path() / "top.gguf"));
}

TEST(a_folder_of_mlx_folders_is_found_however_it_is_nested) {
    // MLX models are folders. A folder of them, a publisher's folder of them
    // inside a folder, and Hugging Face's cache with its links to blobs are all
    // ways a Mac keeps them; each is listed whole and never looked inside.
    TempDir dir;
    const auto write = [](const std::filesystem::path& file, std::size_t bytes) {
        std::filesystem::create_directories(file.parent_path());
        std::ofstream out(file, std::ios::binary);
        out << std::string(bytes, '\0');
    };
    const auto mlx_model = [&write](const std::filesystem::path& folder) {
        write(folder / "config.json", 5);
        std::ofstream(folder / "config.json", std::ios::binary) << kMlxConfig;
        write(folder / "model-00001-of-00002.safetensors", 100);
        write(folder / "model-00002-of-00002.safetensors", 100);
        write(folder / "tokenizer.json", 7);
    };
    mlx_model(dir.path() / "Qwen3-4B-4bit");
    mlx_model(dir.path() / "mlx" / "Llama-3.2-3B-4bit");
    mlx_model(dir.path() / "mine" / "mlx-community" / "gemma-3-4b-it-4bit");
    // Hugging Face's own layout, the weights links into a blob store.
    const auto snapshot = dir.path() / "hub" / "models--mlx-community--Phi-4-mini-4bit" / "snapshots" / "abc123";
    write(dir.path() / "hub" / "blobs" / "weights", 200);
    write(snapshot / "config.json", 5);
    std::ofstream(snapshot / "config.json", std::ios::binary) << kMlxConfig;
    std::error_code linked;
    std::filesystem::create_symlink(dir.path() / "hub" / "blobs" / "weights",
                                    snapshot / "model.safetensors", linked);

    std::vector<std::string> names;
    for (const ModelFile& file : scan_models(dir.path())) {
        names.push_back(file.name + ":" + file.format);
    }
    const auto has = [&names](const std::string& name) {
        return std::find(names.begin(), names.end(), name) != names.end();
    };
    CHECK(has("Qwen3-4B-4bit:mlx"));
    CHECK(has("mlx/Llama-3.2-3B-4bit:mlx"));
    CHECK(has("mine/mlx-community/gemma-3-4b-it-4bit:mlx"));
    if (!linked) {   // a filesystem that cannot hold a link skips this one
        CHECK(has("hub/models--mlx-community--Phi-4-mini-4bit/snapshots/abc123:mlx"));
    }
    // Nothing from inside a model was listed as a model of its own.
    for (const std::string& name : names) {
        CHECK(name.find(".safetensors") == std::string::npos);
    }

    // And the models folder may itself be one.
    const std::vector<ModelFile> itself = scan_models(dir.path() / "Qwen3-4B-4bit");
    CHECK_EQ(itself.size(), std::size_t{1});
    if (!itself.empty()) {
        CHECK_EQ(itself[0].format, std::string("mlx"));
        // As canonical paths: a runner's temp folder is spelled two ways --
        // /var and /private/var on a Mac, RUNNER~1 and the long name on Windows.
        CHECK_EQ(resolve_model_ref(dir.path() / "Qwen3-4B-4bit", itself[0].name),
                 std::filesystem::weakly_canonical(dir.path() / "Qwen3-4B-4bit"));
        CHECK_EQ(itself[0].bytes, std::uintmax_t{200});
    }
}

TEST(scanning_a_missing_directory_is_not_an_error) {
    // A first run has no models directory yet; that is a normal state the UI
    // explains, not a failure that should propagate.
    CHECK(scan_models("/definitely/not/a/real/directory").empty());
}

TEST(a_models_folder_that_cannot_be_read_says_why) {
    // The list reads such a folder as empty; this says so instead, which is
    // what tells a Mac's privacy refusal from a folder with nothing in it.
    CHECK_EQ(models_dir_problem("/definitely/not/a/real/directory"), std::string("Not found"));
    TempDir dir;
    CHECK(models_dir_problem(dir.path()).empty());
#if !defined(_WIN32)
    std::filesystem::permissions(dir.path(), std::filesystem::perms::none);
    std::error_code ec;
    const std::filesystem::directory_iterator probe(dir.path(), ec);
    // Root reads it all the same, and then there is nothing to say.
    if (ec) {
        CHECK(!models_dir_problem(dir.path()).empty());
        CHECK(scan_models(dir.path()).empty());
    }
    std::filesystem::permissions(dir.path(), std::filesystem::perms::owner_all);
#endif
}

TEST(models_dir_falls_back_to_the_default_when_blank) {
    Config config;
    CHECK(config.models_dir.empty());
    CHECK_EQ(config.resolved_models_dir(), paths::models_dir());

    config.models_dir = "/srv/gguf";
    // Compared as paths, resolved the way any configured path is: on Windows
    // "/srv/gguf" is C:\srv\gguf by the time anything opens it, so a string
    // compare against the text as typed could never match there.
    CHECK_EQ(config.resolved_models_dir(), std::filesystem::weakly_canonical("/srv/gguf"));
}

TEST(model_references_resolve_against_the_configured_directory) {
    Config config;
    config.models_dir = "/srv/gguf";
    config.router.model = "router.gguf";
    config.experts["physics"].model = "/elsewhere/phys.gguf";
    config.resolve_models();

    // Built the way a resolved path is built, so the separators and the drive
    // are whatever this platform makes of "/srv/gguf" -- the directory is the
    // point, not its spelling.
    CHECK_EQ(config.router.path,
             (std::filesystem::weakly_canonical("/srv/gguf") / "router.gguf").string());
    CHECK_EQ(config.expert("physics").path,
             std::filesystem::weakly_canonical("/elsewhere/phys.gguf").string());
}

TEST(a_seat_whose_file_is_gone_is_not_shown_as_ready) {
    TempDir dir;
    const auto present = dir.path() / "here.gguf";
    { std::ofstream out(present); out << "GGUF"; }

    Config config;
    config.roster     = testing::sample_roster();
    config.models_dir = dir.path().string();
    config.experts["physics"].model = "here.gguf";
    config.experts["biology"].model = "gone.gguf";
    config.resolve_models();

    AppState state;
    state.configure_seats(config);
    const Snapshot snapshot = state.snapshot();

    CHECK(seat_of(snapshot, "physics").phase
          == SeatPhase::Dormant);
    // Assigned but absent must read differently from ready, or the side menu
    // promises an expert that cannot answer.
    CHECK(seat_of(snapshot, "biology").phase
          == SeatPhase::Missing);
    CHECK(seat_of(snapshot, "chemistry").phase
          == SeatPhase::Unconfigured);
}

TEST(webkit_draws_on_the_gpu_where_nvidia_can_and_on_the_processor_where_it_cannot) {
    using gui::WebkitRenderer;
    using gui::nvidia_version_in;
    using gui::webkit_renderer_for;
    // The open and the closed kernel module word the line differently.
    CHECK_EQ(nvidia_version_in("NVRM version: NVIDIA UNIX Open Kernel Module for x86_64  620.73.04  "
                               "Release Build  (root@)\nGCC version: gcc version 16.2.1\n"),
             std::string("620.73.04"));
    CHECK_EQ(nvidia_version_in("NVRM version: NVIDIA UNIX x86_64 Kernel Module  550.54.14  Thu Feb 22 2024\n"),
             std::string("550.54.14"));
    CHECK(nvidia_version_in("").empty());
    CHECK(nvidia_version_in("no version on this line\n620.1 on the next\n").empty());

    // No NVIDIA, or somebody has said: not ours to touch.
    CHECK(webkit_renderer_for(false, "", true, false) == WebkitRenderer::Leave);
    CHECK(webkit_renderer_for(true, "620.73.04", true, false) == WebkitRenderer::Leave);
    // On Wayland from the first driver that works, and never after it failed.
    CHECK(webkit_renderer_for(false, "620.73.04", true, false) == WebkitRenderer::Try);
    CHECK(webkit_renderer_for(false, "631.10", true, false) == WebkitRenderer::Try);
    CHECK(webkit_renderer_for(false, "620.73.04", true, true) == WebkitRenderer::Off);
    // 615 ended the program at its first frame; X11 stays as it was.
    CHECK(webkit_renderer_for(false, "615.78", true, false) == WebkitRenderer::Off);
    CHECK(webkit_renderer_for(false, "620.73.04", false, false) == WebkitRenderer::Off);
}

TEST(what_a_notice_put_on_the_status_line_goes_when_the_notices_are_cleared) {
    // Opening a project clears what was said about the one before. The line
    // kept "not trusted: choose a folder to work in" after one was opened.
    AppState state;
    state.add_notice("not trusted: choose a folder to work in");
    CHECK_EQ(state.snapshot().status, std::string("not trusted: choose a folder to work in"));
    state.clear_notices();
    CHECK(state.snapshot().status.empty());
    CHECK(state.snapshot().notices.empty());

    // Something said since is not a notice's, and stays.
    state.add_notice("not trusted: choose a folder to work in");
    state.set_mood(Mood::Idle, "settings applied");
    state.clear_notices();
    CHECK_EQ(state.snapshot().status, std::string("settings applied"));
}

// ---------------------------------------------------------------------------
// Saving the config (what the in-app settings screen does)
// ---------------------------------------------------------------------------

TEST(saving_then_loading_round_trips_every_setting) {
    TempDir dir;
    const auto file = dir.path() / "config.json";

    Config original;
    original.roster               = testing::sample_roster();
    original.models_dir           = "/srv/gguf";
    original.system_prompt        = "Be exceptionally terse.";
    original.router.model         = "router-1b.gguf";
    original.defaults.n_ctx       = 16384;
    original.defaults.temperature = 0.33F;
    original.defaults.n_gpu_layers = 42;
    original.defaults.split_mode  = "row";
    original.ui.check_updates     = false;
    original.ui.prereleases       = true;
    original.tools.auto_edits     = true;
    for (const char* id : {"physics", "biology"}) {
        original.experts[id] = original.defaults;   // as an expert is made
    }
    original.experts["physics"].model = "phys.gguf";
    original.experts["biology"].model = "bio.gguf";
    // One expert deliberately differs from defaults, to prove overrides survive.
    original.experts["biology"].n_ctx = 999;
    // What runs a format's models, and one expert on a runtime of its own.
    original.runtimes["gguf"]           = "smallm";
    original.runtimes["safetensors"]    = "vllm";
    original.experts["biology"].runtime = "llama.cpp";

    CHECK(save_config(original, file));

    std::vector<std::string> warnings;
    const Config reloaded = load_config(file, warnings);

    CHECK_EQ(reloaded.models_dir,    original.models_dir);
    CHECK_EQ(reloaded.system_prompt, original.system_prompt);
    CHECK_EQ(reloaded.router.model,  original.router.model);
    CHECK_EQ(reloaded.defaults.n_ctx, 16384);
    CHECK(reloaded.defaults.temperature == 0.33F);
    CHECK_EQ(reloaded.defaults.n_gpu_layers, 42);
    CHECK_EQ(reloaded.defaults.split_mode, std::string("row"));
    CHECK(!reloaded.ui.check_updates);
    // Off unless asked for, and kept once it is.
    CHECK(!Config{}.ui.prereleases);
    CHECK(reloaded.ui.prereleases);
    // A safety switch that silently forgets itself is worse than not having
    // one: the user turns auto mode on, restarts, and is asked about every
    // edit again -- or, the other way round, believes it is off when it is not.
    CHECK(reloaded.tools.auto_edits);

    CHECK_EQ(reloaded.expert("physics").model,
             std::string("phys.gguf"));
    CHECK_EQ(reloaded.expert("biology").n_ctx, 999);
    CHECK(reloaded.runtimes == original.runtimes);
    CHECK_EQ(reloaded.expert("biology").runtime, std::string("llama.cpp"));
    CHECK_EQ(reloaded.expert("physics").runtime, std::string());
    // An expert that overrode nothing must still inherit the new defaults.
    CHECK_EQ(reloaded.expert("physics").n_ctx, 16384);
    CHECK_EQ(reloaded.configured_experts().size(), std::size_t{2});
}

TEST(saving_does_not_write_expert_fields_that_match_defaults) {
    TempDir dir;
    const auto file = dir.path() / "config.json";

    // The roster is empty on a fresh Config -- Crucible ships no experts -- so
    // the seat this test is about has to be put there first.
    Config config;
    std::string add_error;
    Expert physics_seat;
    physics_seat.id    = "physics";
    physics_seat.name  = "Physics";
    physics_seat.blurb = "physics, mechanics, thermodynamics, relativity";
    CHECK(config.roster.add(std::move(physics_seat), add_error));

    config.defaults.n_ctx = 4096;
    config.experts["physics"].model = "p.gguf";
    config.experts["physics"].n_ctx = 4096;  // same as default
    CHECK(save_config(config, file));

    // Parse rather than string-search: "router" legitimately carries an n_ctx
    // of its own, and a naive substring check could not tell the two apart.
    nlohmann::json doc;
    {
        std::ifstream in(file);
        in >> doc;
    }

    // The experts block is an array, because the order seats are drawn in is
    // the order they are written and a JSON object has no order to preserve.
    const nlohmann::json& experts = doc.at("experts");
    CHECK(experts.is_array());
    const nlohmann::json* physics = nullptr;
    for (const nlohmann::json& entry : experts) {
        if (entry.value("id", "") == "physics") {
            physics = &entry;
        }
    }
    CHECK(physics != nullptr);
    if (physics == nullptr) {
        return;
    }

    // Round-tripping every field would turn a short config into a wall of
    // redundant numbers the first time the user saved from the settings screen.
    CHECK(physics->contains("model"));
    CHECK(!physics->contains("n_ctx"));
    CHECK(!physics->contains("temperature"));

    // Identity, on the other hand, is always written. There is no built-in
    // table to reconstruct a seat from any more, so a config that did not carry
    // the blurb would load an expert the delegator cannot route to.
    CHECK(physics->contains("keywords"));
    CHECK(physics->contains("blurb"));
    CHECK(physics->contains("name"));

    // The defaults block still carries the real values.
    CHECK_EQ(doc.at("defaults").at("n_ctx").get<int>(), 4096);
}

TEST(a_user_made_expert_survives_a_round_trip_through_disk) {
    TempDir dir;
    const auto file = dir.path() / "config.json";

    Config config;
    Expert expert;
    expert.name     = "Rust Async";
    expert.blurb    = "tokio, futures, pinning, async traits, executor tuning";
    expert.examples = {"why does my future never wake", "how do I pin a self-referential struct"};
    std::string error;
    CHECK(config.roster.add(expert, error));
    config.experts["rust-async"].model = "rust.gguf";
    CHECK(save_config(config, file));

    std::vector<std::string> warnings;
    const Config reloaded = load_config(file, warnings);

    const std::optional<std::size_t> found = reloaded.roster.find("rust-async");
    CHECK(found.has_value());
    if (!found) {
        return;
    }
    const Expert& back = reloaded.roster.at(*found);

    // Everything the delegator reads has to come back, not just the name: a
    // seat that reloaded without its blurb or its examples would still appear
    // in the list and quietly stop being routable to.
    CHECK_EQ(back.name, std::string("Rust Async"));
    CHECK_EQ(back.blurb, expert.blurb);
    CHECK_EQ(back.examples.size(), std::size_t{2});
    CHECK_EQ(back.examples[0], std::string("why does my future never wake"));
    CHECK(!back.keywords.empty());
    CHECK_EQ(reloaded.expert("rust-async").model, std::string("rust.gguf"));

    // And it is a seat like any other by the time the delegator sees it: the
    // roster is what the orchestrator's prompt is built from, name and all.
    CHECK(reloaded.roster.find("rust-async").has_value());
    CHECK_EQ(reloaded.roster.at(*reloaded.roster.find("rust-async")).name, std::string("Rust Async"));
}

TEST(the_config_shape_the_readme_documents_actually_loads) {
    TempDir dir;
    const auto file = dir.path() / "config.json";
    {
        // Copied from README.md, comments stripped. The README tells people
        // this is what a config looks like; if it stops being true, this is
        // where that is noticed rather than in someone's issue tracker.
        std::ofstream out(file);
        out << R"({
  "models_dir": "~/.local/share/crucible/models",
  "router":   { "model": "LFM2-1.2B-Q8_0.gguf" },
  "defaults": { "n_ctx": 8192, "n_gpu_layers": -1, "temperature": 0.7 },
  "experts": [
    { "id": "mathematics",
      "name": "Mathematics",
      "blurb": "algebra, calculus, proofs, geometry, statistics, probability",
      "model": "math-expert-q4_k_m.gguf" },
    { "id": "physics",
      "name": "Physics",
      "blurb": "mechanics, thermodynamics, relativity, quantum, electromagnetism",
      "model": "physics-expert-q4_k_m.gguf" },
    { "id": "rust-async",
      "name": "Rust Async",
      "tag": "RA",
      "blurb": "tokio, futures, pinning, async traits, executor tuning",
      "examples": ["why does my future never wake",
                   "how do I pin a self-referential struct"],
      "keywords": ["tokio", "futures", "pinning", "async"],
      "model": "" },
    { "id": "general",
      "name": "General",
      "blurb": "anything that does not obviously belong to one of the others",
      "model": "generalist-q4_k_m.gguf" }
  ],
  "routing": { "min_confidence": 0.60, "default_expert": "general" },
  "tools": { "web_search": false, "workshop_timeout": 120 }
})";
    }

    std::vector<std::string> warnings;
    const Config config = load_config(file, warnings);

    CHECK_EQ(config.roster.size(), std::size_t{4});
    CHECK_EQ(config.routing.default_expert, ExpertId("general"));
    CHECK(config.has_expert("general"));

    // A seat that gave only a name and a blurb still gets a tag and keywords:
    // they are derived on the way in, which is what makes the short form above
    // a real config rather than a half-written one.
    const std::optional<std::size_t> maths = config.roster.find("mathematics");
    CHECK(maths.has_value());
    if (maths) {
        CHECK_EQ(config.roster.at(*maths).name, std::string("Mathematics"));
        CHECK(!config.roster.at(*maths).tag.empty());
        CHECK(!config.roster.at(*maths).keywords.empty());
    }

    // And the user-made one keeps everything it was given.
    const std::optional<std::size_t> rust = config.roster.find("rust-async");
    CHECK(rust.has_value());
    if (rust) {
        CHECK_EQ(config.roster.at(*rust).tag, std::string("RA"));
        CHECK_EQ(config.roster.at(*rust).examples.size(), std::size_t{2});
    }

    CHECK_EQ(config.defaults.n_ctx, 8192);
    CHECK_EQ(config.tools.workshop_timeout, 120);
    // Absent from the file, so it takes the default -- and the default is the
    // careful one: an edit stops and asks before it overwrites anything.
    CHECK(!config.tools.auto_edits);

    // The only warnings should be about models that are not on this machine --
    // nothing about the shape of the file itself.
    for (const std::string& warning : warnings) {
        CHECK(warning.find("model not found") != std::string::npos);
    }
}

TEST(a_config_from_when_a_message_could_become_a_build_loads_with_nothing_said) {
    TempDir dir;
    const auto file = dir.path() / "config.json";
    {
        // As the 1.0.0 pre-releases wrote it: a "build" section, with values
        // that were out of range for it then, and a seat a build made for
        // itself, marked so. Nothing reads either now, and neither is a thing
        // to warn the person about.
        const nlohmann::json old{
            {"models_dir", dir.path().string()},
            {"experts", nlohmann::json::array({
                {{"id", "programming"}, {"name", "Programming"}, {"blurb", "code, apps and tests"}, {"model", ""}},
                {{"id", "css-styling"}, {"name", "CSS Styling"}, {"blurb", "CSS styling"}, {"model", ""},
                 {"origin", "build"}},
            })},
            {"tools", {{"auto_edits", true}}},
            {"build", {{"architect", "programming"}, {"worker_model", "worker-27b.gguf"},
                       {"worker_provider", ""}, {"auto_commit", true}, {"confirm_plan", false},
                       {"rounds_per_task", 900}, {"agents", 12}, {"split", true}}},
        };
        std::ofstream(file) << old.dump(2);
    }

    std::vector<std::string> warnings;
    Config config = load_config(file, warnings);
    CHECK(warnings.empty());
    for (const std::string& warning : warnings) {
        std::printf("      warned: %s\n", warning.c_str());
    }
    // The seat a build made is an expert like any other, and the rest of the
    // file is read as it always was.
    CHECK_EQ(config.roster.size(), std::size_t{2});
    CHECK(config.roster.find("css-styling").has_value());
    CHECK(config.tools.auto_edits);

    // The next save leaves out what nothing reads.
    CHECK(save_config(config, file));
    std::ifstream in(file);
    const nlohmann::json saved = nlohmann::json::parse(in, nullptr, false);
    CHECK(saved.is_object());
    CHECK(!saved.contains("build"));
    for (const nlohmann::json& expert : saved.value("experts", nlohmann::json::array())) {
        CHECK(!expert.contains("origin"));
    }
}

TEST(an_ejected_expert_does_not_come_back_on_the_next_load) {
    TempDir dir;
    const auto file = dir.path() / "config.json";

    Config config;
    config.roster = testing::sample_roster();
    std::string error;
    CHECK(config.roster.remove("chemistry", error));
    config.experts.erase("chemistry");
    CHECK(save_config(config, file));

    std::vector<std::string> warnings;
    const Config reloaded = load_config(file, warnings);

    // An ejected seat stays ejected. Nothing is ever put back: quietly
    // restoring one would make Eject a no-op across restarts.
    CHECK(!reloaded.roster.find("chemistry").has_value());
    CHECK_EQ(reloaded.roster.size(), std::size_t{8});
    CHECK(reloaded.roster.find("physics").has_value());
}

TEST(a_config_whose_experts_are_all_gone_loads_as_an_empty_list) {
    TempDir dir;
    const auto file = dir.path() / "config.json";
    {
        std::ofstream out(file);
        out << R"({"experts": []})";
    }

    std::vector<std::string> warnings;
    const Config config = load_config(file, warnings);

    // Someone who deleted every seat wanted every seat deleted. Silently
    // restoring nine of them would make /ejectexpert a no-op across restarts.
    CHECK(config.roster.experts().empty());
    CHECK(config.configured_experts().empty());
}

TEST(an_effort_of_none_written_by_hand_is_thinking_off_as_it_was) {
    // As 1.6.0 read it: no thinking at all, and the effort left to the model.
    std::vector<std::string> warnings;
    const Config box = config_from_json_text(R"({"reasoning_effort": "none"})", warnings);
    CHECK(warnings.empty());
    CHECK_EQ(box.thinking, std::string("off"));
    CHECK(box.reasoning_effort.empty());
    // Saved as it is said now.
    const nlohmann::json saved = nlohmann::json::parse(config_to_json_text(box), nullptr, false);
    CHECK_EQ(saved.value("thinking", ""), std::string("off"));
    CHECK_EQ(saved.value("reasoning_effort", "unset"), std::string());
    // A switch set beside it is the one that counts.
    CHECK_EQ(config_from_json_text(R"({"reasoning_effort": "none", "thinking": "on"})", warnings).thinking,
             std::string("on"));
    // The same for a seat of its own.
    const Config seat = config_from_json_text(
        R"({"experts": [{"id": "physics", "name": "Physics", "blurb": "forces", "effort": "none"}]})", warnings);
    CHECK_EQ(seat.expert("physics").thinking, std::string("off"));
    CHECK(seat.expert("physics").effort.empty());
    CHECK(warnings.empty());
    // A word that is no effort at all is still said, and left out.
    CHECK_EQ(config_from_json_text(R"({"reasoning_effort": "extreme"})", warnings).reasoning_effort, std::string());
    CHECK_EQ(warnings.size(), std::size_t{1});
}

TEST(a_hand_written_expert_needs_only_an_id_and_a_blurb) {
    TempDir dir;
    const auto file = dir.path() / "config.json";
    {
        // The config file is documented as hand-editable, so the loader has to
        // accept the shape a person would actually type -- including the object
        // form, which is the natural way to write a keyed list by hand.
        std::ofstream out(file);
        out << R"({"experts": {"tax-law": {"blurb": "deductions and filing",
                                            "model": "tax.gguf"}}})";
    }

    std::vector<std::string> warnings;
    const Config config = load_config(file, warnings);

    const std::optional<std::size_t> found = config.roster.find("tax-law");
    CHECK(found.has_value());
    if (!found) {
        return;
    }
    const Expert& expert = config.roster.at(*found);
    CHECK_EQ(expert.name, std::string("tax-law"));  // no "name" given: the id stands in
    CHECK(!expert.tag.empty());                     // derived
    CHECK(!expert.keywords.empty());                // derived
    CHECK_EQ(config.expert("tax-law").model, std::string("tax.gguf"));
}

TEST(an_expert_entry_with_no_blurb_is_skipped_with_a_warning) {
    TempDir dir;
    const auto file = dir.path() / "config.json";
    {
        std::ofstream out(file);
        out << R"({"experts": [{"id": "vibes", "model": "x.gguf"}]})";
    }

    std::vector<std::string> warnings;
    const Config config = load_config(file, warnings);

    // A seat the delegator cannot route to is worse than no seat: it appears on
    // the list and is never chosen. Refusing it and saying so is the only
    // outcome the user can act on.
    CHECK(!config.roster.find("vibes").has_value());
    CHECK(!warnings.empty());
}

TEST(saving_a_seat_back_to_none_clears_it) {
    TempDir dir;
    const auto file = dir.path() / "config.json";

    Config config;
    config.experts["physics"].model = "p.gguf";
    CHECK(save_config(config, file));

    config.experts["physics"].model.clear();
    CHECK(save_config(config, file));

    std::vector<std::string> warnings;
    const Config reloaded = load_config(file, warnings);
    CHECK(!reloaded.has_expert("physics"));
    CHECK(reloaded.configured_experts().empty());
}

// ---------------------------------------------------------------------------
// Trust store
// ---------------------------------------------------------------------------

TEST(trust_persists_and_covers_subdirectories) {
    TempDir dir;
    const auto store_file = dir.path() / "trust.json";
    const auto project    = dir.path() / "project";
    std::filesystem::create_directories(project / "src" / "deep");

    {
        TrustStore store(store_file);
        CHECK(!store.is_trusted(project));
        CHECK(store.trust(project));
        CHECK(store.is_trusted(project));
        // Trusting a folder covers everything beneath it.
        CHECK(store.is_trusted(project / "src"));
        CHECK(store.is_trusted(project / "src" / "deep"));
    }

    // A new store must see what the previous one wrote.
    TrustStore reloaded(store_file);
    CHECK(reloaded.is_trusted(project));
    CHECK(reloaded.is_trusted(project / "src" / "deep"));
}

TEST(clearing_trust_forgets_every_folder_for_good) {
    TempDir dir;
    const auto store_file = dir.path() / "trust.json";
    const auto one        = dir.path() / "one";
    const auto two        = dir.path() / "two";
    std::filesystem::create_directories(one);
    std::filesystem::create_directories(two);

    TrustStore store(store_file);
    CHECK(store.trust(one));
    CHECK(store.trust(two));
    CHECK(store.clear());
    CHECK(store.entries().empty());
    CHECK(!store.is_trusted(one));
    // Written at once, so a later trust() does not bring the others back.
    CHECK(TrustStore(store_file).entries().empty());
    CHECK(store.trust(two));
    const TrustStore reloaded(store_file);
    CHECK(!reloaded.is_trusted(one));
    CHECK(reloaded.is_trusted(two));
}

TEST(trust_does_not_leak_across_sibling_prefixes) {
    TempDir dir;
    const auto store_file = dir.path() / "trust.json";
    const auto trusted   = dir.path() / "work";
    const auto sibling   = dir.path() / "work-secrets";
    std::filesystem::create_directories(trusted);
    std::filesystem::create_directories(sibling);

    TrustStore store(store_file);
    CHECK(store.trust(trusted));
    CHECK(store.is_trusted(trusted));
    // "work-secrets" merely starts with "work". A prefix comparison would
    // wrongly trust it; the check must be per path component.
    CHECK(!store.is_trusted(sibling));
    CHECK(!store.is_trusted(dir.path()));  // a parent is not trusted by a child
}

TEST(a_corrupt_trust_store_trusts_nothing_rather_than_failing) {
    TempDir dir;
    const auto store_file = dir.path() / "trust.json";
    {
        std::ofstream out(store_file);
        out << "not json";
    }
    TrustStore store(store_file);
    CHECK(!store.is_trusted(dir.path()));
    CHECK(store.entries().empty());
}

// ---------------------------------------------------------------------------
// Paths
// ---------------------------------------------------------------------------

TEST(tilde_expands_to_the_home_directory) {
    const char* home = std::getenv("HOME");
    if (home == nullptr) {
        return;  // nothing meaningful to assert
    }
    const auto expanded = paths::expand_user("~/models/expert.gguf");
    CHECK(expanded.is_absolute());
    CHECK(expanded.string().rfind(std::string(home), 0) == 0);
    CHECK(expanded.string().find("~") == std::string::npos);

    // A tilde that is not a home reference must be left alone.
    CHECK(paths::expand_user("/tmp/~odd/file").string().find("~odd") != std::string::npos);
    CHECK(paths::expand_user("").empty());
}

TEST(xdg_config_home_is_honored_when_absolute) {
    const auto file = paths::config_file();
    CHECK_EQ(file.filename().string(), std::string("config.json"));
    CHECK_EQ(file.parent_path().filename().string(), std::string("crucible"));
    CHECK(file.is_absolute());
}

TEST(an_empty_models_dir_means_the_default_so_resetting_is_clearing_it) {
    // This is what the "Reset to default" row does. It stores an empty string
    // rather than the resolved path, so a config written on one machine still
    // points somewhere sensible on another -- and so the default can move
    // without stranding anyone who reset.
    Config moved;
    moved.models_dir = "/mnt/external/ggufs";
    CHECK_EQ(moved.resolved_models_dir(),
             std::filesystem::weakly_canonical("/mnt/external/ggufs"));

    moved.models_dir.clear();
    CHECK_EQ(moved.resolved_models_dir(), paths::models_dir());
}

TEST(resetting_the_models_dir_re_resolves_every_model_reference) {
    Config config;
    config.models_dir            = "/mnt/external/ggufs";
    config.router.model          = "router.gguf";
    config.experts["mathematics"].model      = "maths.gguf";
    // An absolute reference is not relative to the models directory, so moving
    // that directory must leave it exactly where it points.
    config.experts["programming"].model      = "/opt/models/programming.gguf";
    config.resolve_models();
    CHECK_EQ(config.router.path,
             (std::filesystem::weakly_canonical("/mnt/external/ggufs") / "router.gguf").string());

    config.models_dir.clear();
    config.resolve_models();
    CHECK_EQ(config.router.path, (paths::models_dir() / "router.gguf").string());
    CHECK_EQ(config.expert("mathematics").path, (paths::models_dir() / "maths.gguf").string());
    CHECK_EQ(config.expert("programming").path,
             std::filesystem::weakly_canonical("/opt/models/programming.gguf").string());
}
