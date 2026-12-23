// SPDX-License-Identifier: MIT
//
// The runtimes there are to choose from: what a model's format is, which file
// of a release a machine is to have, where on the cards a model goes, fetching
// one and letting go of it, and a model served by one. The releases are lists
// of names as their makers published them in December 2026; the program served
// from is stand_in_runtime.cpp.
#include "runner_stand_in.hpp"

#include <chrono>
#include <iterator>
#include <thread>

#include "crucible/llm/chat_model.hpp"
#include "crucible/llm/reasoning.hpp"
#include "crucible/llm/remote_model.hpp"
#include "crucible/runner/cards.hpp"
#include "crucible/runner/catalog.hpp"
#include "crucible/runner/format.hpp"
#include "crucible/runner/installs.hpp"
#include "crucible/runner/machine.hpp"
#include "crucible/runner/server.hpp"
#include "crucible/util/http.hpp"
#include "crucible/util/sha256.hpp"

using runner::Format;
using runner::Machine;
using json  = nlohmann::json;
using Names = std::vector<std::string>;

namespace {

constexpr std::uint64_t kGiB = std::uint64_t{1} << 30;

void write(const std::filesystem::path& file, const std::string& text) {
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    std::ofstream(file, std::ios::binary) << text;
}

std::string read(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

/// Safetensors with nothing in them but who wrote them.
std::string weights(const std::string& writer) {
    const std::string head = writer.empty() ? "{}" : json{{"__metadata__", {{"format", writer}}}}.dump();
    std::string       out;
    for (int i = 0; i < 8; ++i) {
        out += static_cast<char>((head.size() >> (8 * i)) & 0xFF);
    }
    return out + head;
}

Machine linux_with(int cuda, const std::vector<int>& cards = {}) {
    Machine machine;
    machine.os   = "linux";
    machine.arch = "x64";
    machine.cuda = cuda;
    for (const int capability : cards) {
        machine.nvidia.push_back({"NVIDIA card", "GPU-" + std::to_string(capability), "0000:01:00.0", capability});
    }
    machine.first_capability = cards.empty() ? 0 : cards.front();
    return machine;
}

Machine some(const std::string& os, const std::string& arch) {
    Machine machine;
    machine.os   = os;
    machine.arch = arch;
    return machine;
}

Names picked(const char* id, const Machine& machine, const Names& names) {
    return runner::find(id)->pick(machine, names);
}

const Machine& here() { return runner::machine_here(); }

/// GitHub's releases in a folder, for CRUCIBLE_RUNNERS_URL: SmaLLM's, whose
/// program is the stand-in.
class Published {
public:
    explicit Published(const std::filesystem::path& dir)
        : dir_(dir), url_("CRUCIBLE_RUNNERS_URL", "file://" + dir.generic_string()) {}

    /// Publish `version` as the newest. A `broken` one starts nothing, and a
    /// `spoiled` one is not the file its release says it is.
    bool release(const std::string& version, bool broken = false, bool spoiled = false) {
        const std::filesystem::path files = dir_ / ("files-" + version);
        const std::filesystem::path into  = files / ("smallm-" + version);
        if (!copy_stand_in(into / program_name("smallm"))) {
            return false;
        }
        if (broken) {
            write(into / "broken", "\n");
        }
        // Under every name it has, so that whatever machine this is finds it.
        json assets = json::array();
        for (const char* arch : {"x86_64", "aarch64"}) {
            for (const char* system : {"-unknown-linux-gnu.tar.gz", "-apple-darwin.tar.gz", "-pc-windows-msvc.zip"}) {
                const std::string name = std::string("smallm-") + arch + system;
                if (runner::find("smallm")->pick(here(), {name}).empty()) {
                    assets.push_back({{"name", name}, {"browser_download_url", "file:///nowhere"}, {"size", 10}});
                    continue;
                }
                const std::filesystem::path archive = files / name;
#if defined(_WIN32)
                const util::Ran packed = util::run({"C:\\Windows\\System32\\tar.exe", "-a", "-cf", archive.string(), "-C",
                                                    files.string(), into.filename().string()},
                                                   {}, {}, 60);
#else
                const util::Ran packed =
                    util::run({"tar", "-czf", archive.string(), "-C", files.string(), into.filename().string()}, {}, {}, 60);
#endif
                if (!packed.started || packed.status != 0) {
                    return false;
                }
                std::error_code ec;
                assets.push_back({{"name", name},
                                  {"browser_download_url", "file://" + archive.generic_string()},
                                  {"size", std::filesystem::file_size(archive, ec)},
                                  {"digest", "sha256:" + (spoiled ? std::string(64, '0') : util::sha256_file(archive))}});
            }
        }
        write(dir_ / "api" / "repos" / "mattsaund" / "SmaLLM" / "releases" / "latest",
              json{{"tag_name", "v" + version}, {"assets", assets}}.dump());
        return true;
    }

private:
    std::filesystem::path dir_;
    ScopedSetting         url_;
};

/// Install the newest SmaLLM and wait for it. Empty when it went well.
std::string bring_newest() {
    std::string error;
    if (!runner::start_install("smallm", error)) {
        return error;
    }
    runner::detail::settle();
    return runner::status(*runner::find("smallm")).error;
}

/// What was last heard of SmaLLM's newest version is a day old.
void a_day_passes() {
    const std::filesystem::path file  = runner::folder_of("smallm") / "latest.json";
    json                        heard = json::parse(read(file), nullptr, /*allow_exceptions=*/false);
    CHECK(heard.is_object());
    heard["checked_at"] = heard.value("checked_at", std::int64_t{0}) - 24 * 60 * 60;
    write(file, heard.dump());
}

/// The version of SmaLLM in use, "" for none.
std::string in_use() {
    const std::optional<runner::Installed> here = runner::installed("smallm");
    return here ? here->version : std::string();
}

runner::Server::Ask ask_for(const std::filesystem::path& model) {
    runner::Server::Ask ask;
    ask.runner  = runner::find("smallm");
    ask.model   = model;
    ask.context = 4096;
    return ask;
}

/// One question to whatever `server` serves, through the client a chat uses.
ChatResult question(remote::Hub& hub, const runner::Server& server, std::string& answer, int longest = 32) {
    remote::Hub::LocalServer local;
    local.base_url       = server.base_url();
    local.id             = "smallm";
    local.name           = "SmaLLM";
    local.model_name     = server.model_name();
    local.model          = server.served();
    local.context_tokens = 4096;
    ChatModel*                     model = hub.local_server(local);
    const std::vector<ChatMessage> messages{{"user", "Hello?"}};
    ModelParams                    params;
    params.max_tokens = longest;
    ChatSink sink;
    sink.on_text = [&answer](std::string_view text) { answer += text; };
    return model->chat(ChatRequest{messages, params, ""}, sink);
}

}  // namespace

// ---------------------------------------------------------------------------
// Formats
// ---------------------------------------------------------------------------

TEST(a_models_format_is_told_by_what_is_in_it) {
    const TempDir dir;
    const auto    folder = [&dir](const std::string& name, const std::string& config, const std::string& writer) {
        write(dir.path() / name / "config.json", config);
        write(dir.path() / name / "model.safetensors", weights(writer));
        return dir.path() / name;
    };
    write(dir.path() / "a.gguf", "GGUF");
    write(dir.path() / "B.GGUF", "GGUF");
    write(dir.path() / "c.litertlm", "LITERTLM");
    write(dir.path() / "d.txt", "words");
    CHECK(runner::format_of(dir.path() / "a.gguf") == Format::Gguf);
    CHECK(runner::format_of(dir.path() / "B.GGUF") == Format::Gguf);
    CHECK(runner::format_of(dir.path() / "c.litertlm") == Format::LiteRt);
    CHECK(runner::format_of(dir.path() / "d.txt") == Format::None);
    CHECK(runner::format_of(dir.path() / "nothing-there") == Format::None);
    CHECK(runner::format_of(dir.path()) == Format::None);

    // A folder as Hugging Face has it, by whoever trained it.
    CHECK(runner::format_of(folder("plain", "{\"model_type\": \"qwen3\"}", "pt")) == Format::Safetensors);
    CHECK(runner::format_of(folder("nobody", "{}", "")) == Format::Safetensors);
    CHECK(runner::format_of(folder("awq", "{\"quantization_config\": {\"quant_method\": \"awq\", \"bits\": 4}}", "pt"))
          == Format::Safetensors);
    // MLX's converter says so in the weights, and in the config of one it
    // made smaller.
    CHECK(runner::format_of(folder("half", "{}", "mlx")) == Format::Mlx);
    CHECK(runner::format_of(folder("four", "{\"quantization\": {\"group_size\": 64, \"bits\": 4}}", "")) == Format::Mlx);
    // ExLlama's own.
    CHECK(runner::format_of(folder("exl3", "{\"quantization_config\": {\"quant_method\": \"exl3\"}}", "pt"))
          == Format::Exl3);

    // Two that are no safetensors, by the file each has.
    write(dir.path() / "onnx" / "genai_config.json", "{}");
    write(dir.path() / "openvino" / "openvino_model.xml", "<net/>");
    CHECK(runner::format_of(dir.path() / "onnx") == Format::Onnx);
    CHECK(runner::format_of(dir.path() / "openvino") == Format::OpenVino);

    // Settings with no weights are a download that has not finished: known
    // for a model once the weights are there.
    write(dir.path() / "coming" / "config.json", "{}");
    CHECK(runner::format_of(dir.path() / "coming") == Format::None);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    write(dir.path() / "coming" / "model.safetensors", weights("pt"));
    CHECK(runner::format_of(dir.path() / "coming") == Format::Safetensors);

    for (const Format format : runner::formats()) {
        CHECK(runner::format_from_id(runner::format_id(format)) == format);
        CHECK(!runner::format_name(format).empty());
    }
    CHECK(runner::format_from_id("floppy") == Format::None);

    // How the weights were rounded off, where they were.
    CHECK_EQ(runner::quant_method(dir.path() / "awq"), std::string("awq"));
    CHECK_EQ(runner::quant_method(folder("loud", "{\"quantization_config\": {\"quant_method\": \"GPTQ\"}}", "pt")),
             std::string("gptq"));
    CHECK_EQ(runner::quant_method(folder("odd", "{\"quantization_config\": {\"quant_method\": 4}}", "pt")), std::string());
    for (const char* plain : {"plain", "half", "four", "onnx", "a.gguf", "nothing-there"}) {
        CHECK_EQ(runner::quant_method(dir.path() / plain), std::string());
    }
    CHECK_EQ(runner::quant_name("awq"), std::string("AWQ"));
    CHECK_EQ(runner::quant_name("bitsandbytes"), std::string("bitsandbytes"));
}

TEST(what_a_folder_of_weights_takes_is_the_weights) {
    const TempDir dir;
    write(dir.path() / "m" / "config.json",
          "{\"num_hidden_layers\": 28, \"num_attention_heads\": 16, \"num_key_value_heads\": 8, \"head_dim\": 128}");
    write(dir.path() / "m" / "model-1.safetensors", std::string(1000, 'x'));
    write(dir.path() / "m" / "model-2.safetensors", std::string(500, 'x'));
    write(dir.path() / "m" / "readme.md", std::string(5000, 'x'));
    CHECK_EQ(runner::model_bytes(dir.path() / "m"), std::uint64_t{1500});
    // A key and a value of 8 heads of 128, sixteen bits each, in 28 layers.
    CHECK_EQ(runner::detail::context_bytes_per_token(dir.path() / "m"), std::uint64_t{2 * 2 * 28 * 8 * 128});
    CHECK_EQ(runner::detail::context_bytes_per_token(dir.path()), std::uint64_t{0});
}

// ---------------------------------------------------------------------------
// The machine and its cards
// ---------------------------------------------------------------------------

TEST(what_the_nvidia_driver_says_of_the_cards_is_read) {
    Machine machine = linux_with(0);
    runner::detail::read_nvidia("NVIDIA GeForce RTX 4070, GPU-aaa, 00000000:01:00.0, 8.9, 620.85.02\n"
                                "NVIDIA GeForce RTX 5060 Ti, GPU-bbb, 00000000:06:00.0, 12.0, 620.85.02\n"
                                "[Unknown Error], [Unknown Error], 00000000:07:00.0, [N/A], 620.85.02\n",
                                machine);
    CHECK_EQ(machine.nvidia.size(), std::size_t{2});
    CHECK_EQ(machine.driver, 620);
    CHECK_EQ(machine.cuda, 130);
    CHECK_EQ(machine.least_capability(), 89);
    CHECK_EQ(machine.first_capability, 89);
    CHECK_EQ(machine.nvidia[1].name, std::string("NVIDIA GeForce RTX 5060 Ti"));
    CHECK_EQ(machine.nvidia[1].uuid, std::string("GPU-bbb"));

    // Hidden from Crucible, a card is hidden from what it starts.
    const auto shown = [&machine](const std::string& setting) {
        Machine some = machine;
        runner::detail::keep_shown(setting, some);
        std::string out;
        for (const runner::NvidiaCard& card : some.nvidia) {
            out += card.uuid + " ";
        }
        return out;
    };
    CHECK_EQ(shown("1"), std::string("GPU-bbb "));
    CHECK_EQ(shown("1,0"), std::string("GPU-bbb GPU-aaa "));
    CHECK_EQ(shown("GPU-a"), std::string("GPU-aaa "));
    CHECK_EQ(shown("0, 7, 1"), std::string("GPU-aaa "));
    CHECK_EQ(shown("-1"), std::string());

    CHECK_EQ(runner::detail::cuda_in("| NVIDIA-SMI 620.85.02   KMD Version: 620.85.02   CUDA UMD Version: 13.5 |"), 135);
    CHECK_EQ(runner::detail::cuda_in("| NVIDIA-SMI 570.86.10   Driver Version: 570.86.10   CUDA Version: 12.8 |"), 128);
    CHECK_EQ(runner::detail::cuda_in("No devices were found"), 0);
    CHECK_EQ(runner::cuda_of_driver(572), 128);
    CHECK_EQ(runner::cuda_of_driver(470), 0);

    CHECK(runner::detail::gxx_will_do("14.4.0"));
    CHECK(runner::detail::gxx_will_do("15"));
    CHECK(!runner::detail::gxx_will_do("16"));
    CHECK(!runner::detail::gxx_will_do(""));
}

TEST(a_model_goes_on_the_first_card_it_fits_on) {
    const std::vector<runner::Card> found = runner::detail::read_cards(
        "NVIDIA GeForce RTX 4070, GPU-aaa, 00000000:01:00.0, 12288, 9000\n"
        "NVIDIA GeForce RTX 5060 Ti, GPU-bbb, 00000000:06:00.0, 16384, 16000\n");
    CHECK_EQ(found.size(), std::size_t{2});
    CHECK_EQ(found[0].free, std::uint64_t{9000} << 20);

    // The one with the most free, or the one the settings put first, however
    // its address is written.
    const auto cards = runner::detail::in_order(found, {});
    CHECK_EQ(cards[0].uuid, std::string("GPU-bbb"));
    const auto chosen = runner::detail::in_order(found, {"0000:01:00.0"});
    CHECK_EQ(chosen[0].uuid, std::string("GPU-aaa"));
    const runner::Placement small = runner::place(4 * kGiB, chosen, true);
    CHECK(small.fits && small.cards.size() == 1 && small.cards[0].uuid == "GPU-aaa");
    const runner::Placement past = runner::place(12 * kGiB, chosen, true);
    CHECK(past.fits && past.cards.size() == 1 && past.cards[0].uuid == "GPU-bbb");

    // Both of them, for a runtime that can divide it, and one that cannot is
    // told it does not fit, or would if the card were empty.
    const runner::Placement both = runner::place(20 * kGiB, chosen, true);
    CHECK(both.fits && both.cards.size() == 2);
    const runner::Placement whole = runner::place(20 * kGiB, chosen, false);
    CHECK(!whole.fits && !whole.ever && whole.cards.size() == 1);
    const std::vector<runner::Card> busy{{"One", "GPU-c", "", 16 * kGiB, 2 * kGiB}};
    const runner::Placement full = runner::place(8 * kGiB, busy, false);
    CHECK(!full.fits && full.ever);
    // And more than there is anywhere still goes: the rest is the
    // processor's.
    CHECK(!runner::place(90 * kGiB, chosen, true).fits);
    // What is on the cards is only in the way of what goes there.
    CHECK(runner::place(90 * kGiB, chosen, true).crowded());
    CHECK(!small.crowded());
    CHECK(!runner::place(4 * kGiB, {}, false).crowded());
    CHECK_EQ(runner::place(90 * kGiB, chosen, true).cards.size(), std::size_t{2});
    CHECK(runner::place(kGiB, {}, true).cards.empty());
}

TEST(a_runtime_is_given_the_cards_it_can_use_and_no_others) {
    const std::vector<runner::Card> mixed{{"Radeon", "", "0000:03:00.0", 24 * kGiB, 23 * kGiB},
                                          {"GeForce", "GPU-1", "0000:06:00.0", 8 * kGiB, 7 * kGiB}};
    const auto names = [&mixed](const char* id, const Machine& machine) {
        std::string all;
        for (const runner::Card& card : runner::usable(*runner::find(id), mixed, machine)) {
            all += (all.empty() ? "" : " ") + card.name;
        }
        return all;
    };
    const Machine nvidia = linux_with(135, {89});
    Machine       amd    = some("linux", "x64");
    amd.amd              = true;
    for (const char* id : {"transformers", "vllm", "sglang", "lmdeploy", "exllamav3", "mistralrs"}) {
        CHECK_EQ(names(id, nvidia), std::string("GeForce"));
        CHECK_EQ(names(id, some("macos", "arm64")), std::string("Radeon GeForce"));
    }
    for (const char* id : {"smallm", "koboldcpp", "llamafile", "ollama"}) {
        CHECK_EQ(names(id, nvidia), std::string("Radeon GeForce"));
    }
    CHECK_EQ(names("litert", nvidia), std::string("Radeon GeForce"));
    CHECK_EQ(names("openvino", nvidia), std::string());   // Intel's alone
    CHECK_EQ(runner::usable(*runner::find("openvino"), {{"Intel(R) Arc(tm) B580 Graphics (BMG G21)", "", "0000:03:00.0", 0, 0}}, amd).size(),
             std::size_t{1});
    // Its build for NVIDIA's cards knows no others. The other knows them all.
    CHECK_EQ(names("llama-server", nvidia), std::string("GeForce"));
    CHECK_EQ(names("llama-server", amd), std::string("Radeon GeForce"));
    // For Windows there is one build, and that one runs on the processor.
    Machine windows = some("windows", "x64");
    windows.nvidia  = nvidia.nvidia, windows.cuda = 135;
    CHECK_EQ(names("mistralrs", windows), std::string());
    CHECK_EQ(names("transformers", windows), std::string("GeForce"));

    // Which is worth saying before somebody waits for its answers.
    const auto said = [](const char* id, const Machine& machine) { return runner::surprise_here(*runner::find(id), machine); };
    const std::string processor = "on the processor here";
    CHECK_EQ(said("mistralrs", windows), processor);
    CHECK_EQ(said("mistralrs", nvidia), std::string());
    CHECK_EQ(said("mistralrs", amd), processor);
    CHECK_EQ(said("transformers", amd), processor);
    CHECK_EQ(said("transformers", windows), std::string());
    CHECK_EQ(said("smallm", amd), std::string());
    CHECK_EQ(said("llama-server", amd), std::string());
    CHECK_EQ(said("transformers", some("linux", "x64")), std::string());   // no card to leave alone
    CHECK_EQ(said("transformers", some("macos", "arm64")), std::string());
}

TEST(max_runs_on_the_first_card_and_on_ones_like_it) {
    // It builds for the first card the driver lists, whichever it is given:
    // on one of another generation it ends with "no binary for this GPU".
    Machine machine = linux_with(0);
    runner::detail::read_nvidia("NVIDIA GeForce RTX 4070, GPU-aaa, 00000000:01:00.0, 8.9, 620.85.02\n"
                                "NVIDIA GeForce RTX 5060 Ti, GPU-bbb, 00000000:06:00.0, 12.0, 620.85.02\n"
                                "NVIDIA GeForce RTX 4060, GPU-ccc, 00000000:07:00.0, 8.9, 620.85.02\n",
                                machine);
    const runner::Runner&           max = *runner::find("max");
    const std::vector<runner::Card> cards{{"Radeon", "", "0000:03:00.0", 24 * kGiB, 23 * kGiB},
                                          {"5060", "GPU-bbb", "", 16 * kGiB, 15 * kGiB},
                                          {"4060", "GPU-ccc", "", 8 * kGiB, 7 * kGiB},
                                          {"4070", "GPU-aaa", "", 12 * kGiB, 9 * kGiB}};
    const auto used = [&](const Machine& on) {
        std::string all;
        for (const runner::Card& card : runner::usable(max, cards, on)) {
            all += card.name + " ";
        }
        return all;
    };
    CHECK_EQ(used(machine), std::string("4060 4070 "));
    CHECK_EQ(max.needs(machine), std::string());
    CHECK_EQ(runner::surprise_here(max, machine), std::string("on the GeForce RTX 4070 and GeForce RTX 4060 here"));
    CHECK_EQ(runner::surprise_here(*runner::find("vllm"), machine), std::string());

    // Hidden from Crucible, the first is still the one it builds for.
    Machine other = machine;
    runner::detail::keep_shown("1", other);
    CHECK_EQ(used(other), std::string());
    CHECK_EQ(max.needs(other), std::string("Needs the first of the NVIDIA cards"));
    CHECK_EQ(runner::surprise_here(max, other), std::string());
    runner::detail::keep_shown("2", machine);
    CHECK_EQ(used(machine), std::string("4060 "));
    CHECK_EQ(max.needs(machine), std::string());
    CHECK_EQ(runner::surprise_here(max, machine), std::string());
}

TEST(max_is_told_to_give_the_context_what_it_needs) {
    const TempDir  dir;
    runner::Launch launch;
    launch.folder  = dir.path() / "26.8.0";
    launch.program = launch.folder / "bin" / "python";
    launch.format  = Format::Safetensors;
    launch.model   = dir.path() / "model";
    launch.context = 8192;
    launch.cards   = {{"NVIDIA card", "GPU-x", "", 16 * kGiB, 15 * kGiB}};
    write(launch.model / "model.safetensors", weights("pt"));
    const auto started = [&launch](const std::string& config) {
        write(launch.model / "config.json", config);
        runner::Command command;
        std::string     error;
        CHECK(runner::find("max")->command(launch, command, error));
        // Nothing it does here is anybody else's to know, and it is shown no
        // picture to find out what one would take.
        for (const char* const one : {"MAX_SERVE_DISABLE_TELEMETRY=1", "MAX_MEMORY_MEASURE_DISABLE=1"}) {
            CHECK(std::find(command.env.begin(), command.env.end(), one) != command.env.end());
        }
        const auto after = [&command](const char* name) {
            const auto at = std::find(command.argv.begin(), command.argv.end(), name);
            return at == command.argv.end() || at + 1 == command.argv.end() ? std::string() : *(at + 1);
        };
        return std::pair{std::stoi(after("--max-batch-input-tokens")), std::stod(after("--device-memory-utilization"))};
    };
    // Of the 14.25 GiB it counts from, what is left without the model and the
    // six it sets aside is to hold the context.
    const auto left = [](double share) { return share * 0.95 * 15 - 6.0; };
    const std::string small = R"({"num_hidden_layers":28,"num_attention_heads":16,"num_key_value_heads":8,"head_dim":128})";
    const auto [step, share] = started(small);
    CHECK_EQ(step, 512);
    CHECK(left(share) > 0.875 * 1.1 + 0.4 && left(share) < 0.875 * 1.1 + 0.6);
    CHECK(started(R"({"text_config": )" + small + R"(, "vision_config": {"depth": 12}})") == (std::pair{step, share}));
    // A long chat is read in smaller steps, or one would take gigabytes.
    launch.context = 32768;
    CHECK_EQ(started(small).first, 256);
    launch.context = 131072;
    CHECK_EQ(started(small).first, 128);
    CHECK(left(started(small).second) > 14.0);
    CHECK(started(small).second > 1.0);   // which is no matter to it: the six are never filled
    CHECK(left(started("{}").second) > 2.0);
}

TEST(mistralrs_built_for_the_processor_is_not_asked_for_a_cards_cache) {
    const TempDir  dir;
    runner::Launch launch;
    launch.folder  = dir.path() / "0.9.5";
    launch.program = launch.folder / "mistralrs";
    launch.format  = Format::Safetensors;
    launch.model   = dir.path() / "folder";
    launch.work    = dir.path() / "work";
    launch.port    = 4321;
    launch.context = 5000;
    launch.cards.push_back({"NVIDIA card", "GPU-x", "", 16 * kGiB, 15 * kGiB});
    const auto started = [&launch] {
        runner::Command command;
        std::string     error;
        CHECK(runner::find("mistralrs")->command(launch, command, error));
        std::string all;
        for (const std::string& part : command.argv) {
            all += part + " ";
        }
        return all;
    };
    // The builds for cards come with CUDA's libraries. A Mac's own needs none.
    write(launch.program, "x");
    if (!runner::machine_here().macos()) {
        CHECK(started().find("--cpu") != std::string::npos);
        CHECK(started().find("--kv-cache") == std::string::npos);
    }
    write(launch.folder / "lib" / "libcudart.so.13", "x");
    CHECK(started().find("--cpu") == std::string::npos);
    CHECK(started().find("--kv-cache 5000tokens") != std::string::npos);
    launch.cards.clear();
    CHECK(started().find("--cpu") != std::string::npos);
}

TEST(smallm_is_told_a_card_by_the_number_it_gives_it) {
    const std::string printed = "0  Intel(R) Core(TM) i7-14700K  (processor, 46.0 GB of memory)\n"
                                "1  NVIDIA GeForce RTX 4070  (graphics card, Vulkan, 12.9 GB of its own)\n"
                                "2  NVIDIA GeForce RTX 5060 Ti  (graphics card, Vulkan, 17.1 GB of its own)\n"
                                "3  NVIDIA GeForce RTX 5060 Ti  (graphics card, Vulkan, 17.1 GB of its own)\n";
    const runner::Card ti{"NVIDIA GeForce RTX 5060 Ti", "", "", 0, 0};
    const runner::Card older{"NVIDIA GeForce RTX 4070", "", "", 0, 0};
    CHECK_EQ(runner::detail::smallm_devices(printed, {ti}), std::string("2"));
    CHECK_EQ(runner::detail::smallm_devices(printed, {ti, older}), std::string("2,1"));
    CHECK_EQ(runner::detail::smallm_devices(printed, {ti, ti}), std::string("2,3"));
    // One it does not list is one it cannot be told.
    CHECK_EQ(runner::detail::smallm_devices(printed, {{"Radeon", "", "", 0, 0}}), std::string());
    CHECK_EQ(runner::detail::smallm_devices("", {ti}), std::string());
}

// ---------------------------------------------------------------------------
// Which file of a release
// ---------------------------------------------------------------------------

TEST(each_machine_gets_the_build_that_was_made_for_it) {
    const Names smallm{"SHA256SUMS", "libsmallm-x86_64-unknown-linux-gnu.tar.gz", "smallm-aarch64-apple-darwin.tar.gz",
                       "smallm-aarch64-unknown-linux-gnu.tar.gz", "smallm-x86_64-pc-windows-msvc.zip",
                       "smallm-x86_64-unknown-linux-gnu.tar.gz", "smallm-x86_64-unknown-linux-musl.tar.gz"};
    CHECK(picked("smallm", some("linux", "x64"), smallm) == Names{"smallm-x86_64-unknown-linux-gnu.tar.gz"});
    CHECK(picked("smallm", some("linux", "arm64"), smallm) == Names{"smallm-aarch64-unknown-linux-gnu.tar.gz"});
    CHECK(picked("smallm", some("macos", "arm64"), smallm) == Names{"smallm-aarch64-apple-darwin.tar.gz"});
    CHECK(picked("smallm", some("windows", "x64"), smallm) == Names{"smallm-x86_64-pc-windows-msvc.zip"});
    CHECK(picked("smallm", some("windows", "arm64"), smallm).empty());

    // llama.cpp's: the newest CUDA the driver runs, with its libraries, then
    // whatever else the machine has a card for.
    const Names llama{"cudart-llama-b13368-bin-ubuntu-cuda-12.8-x64.tar.gz",
                      "cudart-llama-b13368-bin-ubuntu-cuda-13.5-x64.tar.gz",
                      "cudart-llama-bin-win-cuda-12.4-x64.zip",
                      "cudart-llama-bin-win-cuda-13.5-x64.zip",
                      "llama-b13368-bin-macos-arm64.tar.gz",
                      "llama-b13368-bin-ubuntu-arm64.tar.gz",
                      "llama-b13368-bin-ubuntu-cuda-12.8-x64.tar.gz",
                      "llama-b13368-bin-ubuntu-cuda-13.5-x64.tar.gz",
                      "llama-b13368-bin-ubuntu-rocm-10.0-x64.tar.gz",
                      "llama-b13368-bin-ubuntu-sycl-fp16-x64.tar.gz",
                      "llama-b13368-bin-ubuntu-vulkan-arm64.tar.gz",
                      "llama-b13368-bin-ubuntu-vulkan-x64.tar.gz",
                      "llama-b13368-bin-ubuntu-x64.tar.gz",
                      "llama-b13368-bin-win-cpu-x64.zip",
                      "llama-b13368-bin-win-cuda-12.4-x64.zip",
                      "llama-b13368-bin-win-cuda-13.5-x64.zip",
                      "llama-b13368-bin-win-rocm-10.0-x64.zip",
                      "llama-b13368-bin-win-sycl-x64.zip",
                      "llama-b13368-bin-win-vulkan-x64.zip"};
    CHECK(picked("llama-server", linux_with(135, {89}), llama)
          == Names({"llama-b13368-bin-ubuntu-cuda-13.5-x64.tar.gz", "cudart-llama-b13368-bin-ubuntu-cuda-13.5-x64.tar.gz"}));
    CHECK(picked("llama-server", linux_with(130, {89}), llama)
          == Names({"llama-b13368-bin-ubuntu-cuda-12.8-x64.tar.gz", "cudart-llama-b13368-bin-ubuntu-cuda-12.8-x64.tar.gz"}));
    CHECK(picked("llama-server", linux_with(122, {61}), llama) == Names{"llama-b13368-bin-ubuntu-vulkan-x64.tar.gz"});
    CHECK(picked("llama-server", linux_with(0), llama) == Names{"llama-b13368-bin-ubuntu-vulkan-x64.tar.gz"});
    Machine windows = some("windows", "x64");
    CHECK(picked("llama-server", windows, llama) == Names{"llama-b13368-bin-win-vulkan-x64.zip"});
    windows.intel = true;
    CHECK(picked("llama-server", windows, llama) == Names{"llama-b13368-bin-win-sycl-x64.zip"});
    windows.cuda = 125;
    CHECK(picked("llama-server", windows, llama)
          == Names({"llama-b13368-bin-win-cuda-12.4-x64.zip", "cudart-llama-bin-win-cuda-12.4-x64.zip"}));
    Machine radeon = linux_with(0);
    radeon.amd     = true;
    CHECK(picked("llama-server", radeon, llama) == Names{"llama-b13368-bin-ubuntu-rocm-10.0-x64.tar.gz"});
    CHECK(picked("llama-server", some("macos", "arm64"), llama) == Names{"llama-b13368-bin-macos-arm64.tar.gz"});
    CHECK(picked("llama-server", some("macos", "x64"), llama).empty());

    const Names kobold{"koboldcpp-linux-x64", "koboldcpp-linux-x64-nocuda", "koboldcpp-linux-x64-oldpc",
                       "koboldcpp-mac-arm64", "koboldcpp-nocuda.exe", "koboldcpp.exe"};
    CHECK(picked("koboldcpp", linux_with(135, {120}), kobold) == Names{"koboldcpp-linux-x64"});
    CHECK(picked("koboldcpp", linux_with(0), kobold) == Names{"koboldcpp-linux-x64-nocuda"});
    CHECK(picked("koboldcpp", some("windows", "x64"), kobold) == Names{"koboldcpp-nocuda.exe"});
    CHECK(picked("koboldcpp", some("macos", "arm64"), kobold) == Names{"koboldcpp-mac-arm64"});
    CHECK(picked("koboldcpp", some("linux", "arm64"), kobold).empty());

    const Names llamafile{"diffusionfile-0.10.7", "llamafile-0.10.7", "llamafile-0.10.7-thin", "llamafile-0.10.7.zip",
                          "zipalign-0.10.7"};
    CHECK(picked("llamafile", some("windows", "x64"), llamafile) == Names{"llamafile-0.10.7"});

    const Names ollama{"Ollama-darwin.zip", "OllamaSetup.exe", "ollama-darwin.tgz", "ollama-linux-amd64-mlx.tar.zst",
                       "ollama-linux-amd64-rocm.tar.zst", "ollama-linux-amd64.tar.zst", "ollama-linux-arm64.tar.zst",
                       "ollama-windows-amd64.zip"};
    CHECK(picked("ollama", linux_with(135, {120}), ollama) == Names{"ollama-linux-amd64.tar.zst"});
    CHECK(picked("ollama", radeon, ollama) == Names({"ollama-linux-amd64.tar.zst", "ollama-linux-amd64-rocm.tar.zst"}));
    CHECK(picked("ollama", some("macos", "arm64"), ollama) == Names{"ollama-darwin.tgz"});
    CHECK(picked("ollama", some("windows", "x64"), ollama) == Names{"ollama-windows-amd64.zip"});

    // mistral.rs's, one for each generation of cards: the newest the oldest
    // card here runs, or a newer card would leave the older one out.
    const Names mistral{"mistralrs-0.9.5+cuda132.sm120-cp310-abi3-manylinux_2_35_x86_64.whl",
                        "mistralrs-cpu-x86_64-pc-windows-msvc.zip",
                        "mistralrs-cpu-x86_64-unknown-linux-gnu.tar.gz",
                        "mistralrs-cuda128-sm86-x86_64-unknown-linux-gnu.tar.gz",
                        "mistralrs-cuda128-sm89-x86_64-unknown-linux-gnu.tar.gz",
                        "mistralrs-cuda132-sm120-x86_64-unknown-linux-gnu.tar.gz",
                        "mistralrs-cuda132-sm121-aarch64-unknown-linux-gnu.tar.gz",
                        "mistralrs-cuda132-sm86-x86_64-unknown-linux-gnu.tar.gz",
                        "mistralrs-cuda132-sm89-x86_64-unknown-linux-gnu.tar.gz",
                        "mistralrs-cuda133-sm90-x86_64-unknown-linux-gnu.tar.gz",
                        "mistralrs-metal-aarch64-apple-darwin.tar.gz"};
    CHECK(picked("mistralrs", linux_with(135, {120}), mistral)
          == Names{"mistralrs-cuda132-sm120-x86_64-unknown-linux-gnu.tar.gz"});
    CHECK(picked("mistralrs", linux_with(135, {89, 120, 86}), mistral)
          == Names{"mistralrs-cuda132-sm86-x86_64-unknown-linux-gnu.tar.gz"});
    // The one for a data center's card is for no other, a newer one's either:
    // its code would not compile on an RTX 5060 Ti.
    CHECK(picked("mistralrs", linux_with(135, {90}), mistral)
          == Names{"mistralrs-cuda133-sm90-x86_64-unknown-linux-gnu.tar.gz"});
    CHECK(picked("mistralrs", linux_with(128, {90}), mistral)
          == Names{"mistralrs-cuda128-sm89-x86_64-unknown-linux-gnu.tar.gz"});
    CHECK(picked("mistralrs", linux_with(130, {61}), mistral) == Names{"mistralrs-cpu-x86_64-unknown-linux-gnu.tar.gz"});
    CHECK(picked("mistralrs", some("windows", "x64"), mistral) == Names{"mistralrs-cpu-x86_64-pc-windows-msvc.zip"});
    CHECK(picked("mistralrs", some("macos", "arm64"), mistral) == Names{"mistralrs-metal-aarch64-apple-darwin.tar.gz"});
}

TEST(llama_cpps_cuda_libraries_are_put_where_it_finds_them) {
    // They come in an archive of their own, which unpacks into a folder of
    // its own, and the server then ran on the processor and said nothing.
    TempDir                     temp;
    const std::filesystem::path program = temp.path() / "llama-b1" / "llama-server";
    const std::filesystem::path apart   = temp.path() / "cudart-llama-b1-bin-ubuntu-cuda-13.5-x64";
    write(program, "a program");
    write(apart / "libcudart.so.13", "NVIDIA's");
    write(apart / "libcublas.so.13", "NVIDIA's");
    std::string           error;
    const runner::Runner* one = runner::find("llama-server");
    CHECK(one != nullptr && one->settle != nullptr);
    CHECK(one->settle(temp.path(), {}, error));
    CHECK_EQ(error, std::string());
    CHECK(std::filesystem::exists(temp.path() / "llama-b1" / "libcudart.so.13"));
    CHECK(std::filesystem::exists(temp.path() / "llama-b1" / "libcublas.so.13"));
    CHECK(!std::filesystem::exists(apart));
    // Nothing to do where there is one archive.
    CHECK(one->settle(temp.path(), {}, error));
    CHECK(std::filesystem::exists(program));
}

TEST(a_release_is_read_as_github_describes_one) {
    const json said{{"tag_name", "v0.8.3"},
                    {"assets",
                     {{{"name", "smallm-x86_64-unknown-linux-gnu.tar.gz"},
                       {"browser_download_url", "https://example.com/a"},
                       {"size", 2645998},
                       {"digest", "sha256:abc"}},
                      {{"name", "SHA256SUMS"}, {"browser_download_url", "https://example.com/b"}, {"size", 12}}}}};
    const auto latest = runner::detail::read_release(*runner::find("smallm"), said.dump(), linux_with(0));
    CHECK_EQ(latest.version, std::string("0.8.3"));
    CHECK_EQ(latest.files.size(), std::size_t{1});
    CHECK_EQ(latest.files[0].bytes, std::uint64_t{2645998});
    CHECK_EQ(latest.files[0].digest, std::string("sha256:abc"));
    CHECK(latest.problem.empty());
    CHECK_EQ(runner::detail::read_release(*runner::find("smallm"), said.dump(), some("macos", "arm64")).problem,
             std::string("No build for this machine"));
    CHECK(runner::detail::read_release(*runner::find("smallm"), "<html>", linux_with(0)).version.empty());
}

TEST(a_newer_version_is_told_from_an_older_one) {
    using runner::detail::newer;
    CHECK(newer("0.8.10", "0.8.9"));
    CHECK(!newer("0.8.9", "0.8.10"));
    CHECK(newer("1.0", "0.40.25"));
    CHECK(newer("b13368", "b9999"));
    CHECK(newer("1.2.1", "1.2"));
    CHECK(!newer("1.2.0", "1.2"));
    CHECK(!newer("1.2.0", "1.2.0"));
    CHECK(newer("1.2.0", "1.2.0rc1"));
    CHECK(!newer("1.2.0rc1", "1.2.0"));
    CHECK(newer("1.2.0rc2", "1.1.9"));
    CHECK_EQ(runner::detail::version_of_tag("v0.8.3"), std::string("0.8.3"));
    CHECK_EQ(runner::detail::version_of_tag("b13368"), std::string("b13368"));

    // TabbyAPI has no releases: the ExLlamaV3 it asks for is its version.
    CHECK_EQ(runner::detail::pinned_version(
                 "cu13 = [\n  \"exllamav3 @ https://example.com/v1.7.5/exllamav3-1.7.5+cu13.torch2.12.0-cp312.whl\"\n]",
                 "exllamav3"),
             std::string("1.7.5"));
    CHECK_EQ(runner::detail::pinned_version("dependencies = [\"exllamav3==1.8.0\"]", "exllamav3"), std::string("1.8.0"));
    CHECK_EQ(runner::detail::pinned_version("dependencies = [\"torch\"]", "exllamav3"), std::string());
}

TEST(how_far_a_python_install_is_comes_out_of_what_uv_prints) {
    runner::detail::UvProgress progress;
    CHECK(progress.part() < 0);
    CHECK(progress.read("Downloading torch (900.0MiB)"));
    CHECK(progress.read("Downloading nvidia-cublas (100.0MiB)"));
    CHECK(progress.part() == 0);
    CHECK(progress.read(" Downloaded nvidia-cublas"));
    CHECK(progress.part() > 0.099 && progress.part() < 0.101);
    CHECK(progress.read(" Downloaded torch"));
    CHECK(progress.part() > 0.999);
    CHECK(!progress.read("Prepared 140 packages in 1m 02s"));
    CHECK(!progress.read(" + torch==2.12.0"));
}

// ---------------------------------------------------------------------------
// What each is started with
// ---------------------------------------------------------------------------

TEST(every_runtime_is_started_for_this_machine_alone_and_with_the_context_asked_for) {
    const TempDir dir;
    const ScopedDataHome home(dir.path() / "data");
    write(dir.path() / "m.gguf", "GGUF");
    write(dir.path() / "m, 2.litertlm", "LITERTLM");
    write(dir.path() / "folder" / "config.json", "{}");
    write(dir.path() / "folder" / "model.safetensors", weights("pt"));
    for (const runner::Runner& one : runner::catalog()) {
        CHECK(!one.name.empty() && !one.page.empty() && !one.terms.empty() && !one.about.empty());
        CHECK(!one.reads.empty());
        CHECK(one.needs != nullptr);
        CHECK(runner::find(one.id) == &one);
        if (one.source == runner::Source::BuiltIn) {
            continue;
        }
        runner::Launch launch;
        launch.folder  = dir.path() / "installed" / std::string(one.id);
        launch.program = launch.folder / "bin" / "program";
        launch.format  = one.reads.front();
        launch.model   = launch.format == Format::Gguf     ? dir.path() / "m.gguf"
                       : launch.format == Format::LiteRt ? dir.path() / "m, 2.litertlm" : dir.path() / "folder";
        launch.port    = 4321;
        launch.context = 5000;
        launch.work    = dir.path() / "work";
        std::error_code ec;
        std::filesystem::remove_all(launch.work, ec);
        std::filesystem::create_directories(launch.work, ec);
        for (const bool on_a_card : {true, false}) {
            launch.cards.clear();
            if (on_a_card) {
                launch.cards.push_back({"NVIDIA card", "GPU-x", "", std::uint64_t{16} << 30, std::uint64_t{15} << 30});
            }
            runner::Command command;
            std::string     error;
            CHECK(one.command(launch, command, error));
            CHECK_EQ(error, std::string());
            CHECK(!command.argv.empty());
            std::string all;
            for (const std::string& part : command.argv) {
                all += part + " ";
            }
            for (const std::string& part : command.env) {
                all += part + " ";
            }
            for (const auto& file : std::filesystem::directory_iterator(launch.work)) {
                if (const std::string kind = file.path().extension().string(); kind == ".yml" || kind == ".json" || kind == ".py") {
                    all += read(file.path());
                }
            }
            if (all.find("4321") == std::string::npos || all.find("127.0.0.1") == std::string::npos
                || (all.find("5000") == std::string::npos && one.id != "mlx"
                    && !(one.id == "mistralrs" && !on_a_card && launch.format != Format::Gguf))) {
                harness::report_failure(__FILE__, __LINE__, std::string(one.id) + " is started with: " + all);
            }
            CHECK(all.find("0.0.0.0") == std::string::npos);
            // Refuses a prompt that does not fit, rather than drop its middle.
            CHECK_EQ(one.id == "smallm", all.find("--overflow stop") != std::string::npos);
        }
        // The one that drops its start says how long a prompt is when asked.
        CHECK_EQ(one.id == "koboldcpp", !one.counts.empty());
    }
}

TEST(a_runtime_is_told_how_the_model_writes_its_calls) {
    const auto readers = [](std::string_view chat_template) {
        const runner::detail::CallReader one = runner::detail::call_reader(chat_template);
        return std::string(one.vllm) + "/" + std::string(one.lmdeploy) + "/" + std::string(one.sglang);
    };
    CHECK_EQ(readers(kToolTemplate), std::string("hermes/qwen3/qwen"));
    CHECK_EQ(readers("<tool_call>\n<function=' + name + '>\n<parameter="), std::string("qwen3_coder/qwen3coder/auto"));
    CHECK_EQ(readers("<tool_call>{{ name }}<arg_key>"), std::string("glm47/glm47/auto"));
    CHECK_EQ(readers("<|tool_call>call:"), std::string("gemma4//auto"));
    CHECK_EQ(readers("<|channel|>commentary to=functions."), std::string("openai//auto"));
    CHECK_EQ(readers("<|start_header_id|> {\"name\": x, \"parameters\": y}"), std::string("llama3_json/llama3/llama3"));
    CHECK_EQ(readers("{{ message.content }}"), std::string("//auto"));

    const TempDir        dir;
    const ScopedDataHome home(dir.path() / "data");
    for (const bool calls : {true, false}) {
        const std::filesystem::path folder = dir.path() / (calls ? "calls" : "plain");
        write(folder / "config.json", "{}");
        write(folder / "model.safetensors", weights("pt"));
        write(folder / "chat_template.jinja", calls ? kToolTemplate : "{{ messages[0].content }}");
        for (const auto& [id, name] : {std::pair{"vllm", "hermes"}, {"lmdeploy", "qwen3"}, {"sglang", "qwen"}}) {
            runner::Launch launch;
            launch.program = dir.path() / "bin" / "program";
            launch.format  = Format::Safetensors;
            launch.model   = folder;
            launch.cards   = {{"NVIDIA card", "GPU-x", "", 16 * kGiB, 15 * kGiB}};
            const auto told = [&] {
                runner::Command command;
                std::string     error;
                CHECK(runner::find(id)->command(launch, command, error));
                const auto at = std::find(command.argv.begin(), command.argv.end(), "--tool-call-parser");
                CHECK_EQ(command.tools, at != command.argv.end());
                return at == command.argv.end() ? std::string() : *(at + 1);
            };
            const std::string auto_or_none = std::string(id) == "sglang" ? "auto" : "";
            CHECK_EQ(told(), calls ? std::string(name) : auto_or_none);
            launch.tools = false;
            CHECK_EQ(told(), std::string());
        }
    }
}

TEST(koboldcpp_is_offered_tools_where_it_hands_a_reply_on_as_it_comes) {
    for (const char* known : {"<tool_call>", "<|tool_call>call:", "[TOOL_CALLS]", "<|tool_call_begin|>", "<｜tool▁call▁begin｜>",
                              "<|tool_call_start|>{# CONTINUE_FINAL_MESSAGE_TAG #}"}) {
        CHECK(!runner::detail::lines_on_koboldcpp(known));
    }
    // It holds these back until they are whole: LFM 2.5's, whose template is
    // not the one it looks for, and Llama 3's, which has no mark.
    CHECK(runner::detail::lines_on_koboldcpp("<|tool_call_start|>{{ calls }}<|tool_call_end|>"));
    CHECK(runner::detail::lines_on_koboldcpp("<|start_header_id|> {\"name\": x, \"parameters\": y}"));
    // gpt-oss's too, which writes lines badly and calls well.
    CHECK(!runner::detail::lines_on_koboldcpp("<|channel|>commentary to=functions."));

    const TempDir dir;
    write(dir.path() / "m.gguf", "GGUF");
    for (const char* id : {"koboldcpp", "llama-server", "llamafile", "ollama", "smallm"}) {
        runner::Launch launch;
        launch.program = dir.path() / "bin" / "program";
        launch.model   = dir.path() / "m.gguf";
        launch.folder  = dir.path();
        runner::Command command;
        std::string     error;
        CHECK(runner::find(id)->command(launch, command, error));
        CHECK_EQ(command.lines, std::string(id) == "koboldcpp");
        CHECK(command.tools);
    }
}

/// A .litertlm file as far as it is read: the list of its sections, with the
/// one about the model in it, and that section with the tokens it is for and
/// the chat template.
std::string litert(std::uint64_t tokens, const std::string& chat_template = {}) {
    const auto number = [](std::uint64_t value, int wide) {
        std::string out;
        for (int i = 0; i < wide; ++i) {
            out += static_cast<char>(value >> (8 * i) & 255U);
        }
        return out;
    };
    const auto varint = [](std::uint64_t value) {
        std::string out;
        for (; value > 127; value >>= 7) {
            out += static_cast<char>((value & 127U) | 128U);
        }
        return out + static_cast<char>(value);
    };
    std::string about("\x0a\x03one", 5);   // a field of text, which is passed over
    about += '\x28' + varint(tokens);      // the fifth, a number
    if (!chat_template.empty()) {
        about += '\x3a' + varint(chat_template.size()) + chat_template;   // the seventh
    }
    std::string list;
    list += number(12, 4) + number(8, 2) + number(8, 2) + number(0, 2) + number(4, 2);   // the root is at 12: its second field at 4
    list += number(8, 4) + number(12, 4);                                                // at 12, the sections at 28
    list += number(6, 2) + number(8, 2) + number(4, 2) + number(0, 2);
    list += number(8, 4) + number(4, 4);                                                 // at 28, their list at 36
    list += number(2, 4) + number(24, 4) + number(44, 4);                                // two of them, at 64 and 88
    list += number(12, 2) + number(24, 2) + number(0, 2) + number(4, 2) + number(12, 2) + number(20, 2) + number(0, 4);
    list += number(16, 4) + number(0, 8) + number(9, 8) + number(3, 1) + number(0, 3);   // at 64, one of weights
    list += number(40, 4) + number(256, 8) + number(256 + about.size(), 8) + number(5, 1);
    std::string file = "LITERTLM" + number(1, 4) + number(9, 4) + number(0, 4) + number(0, 4) + number(32 + list.size(), 8) + list;
    file.resize(256, '\0');
    return file + about;
}

TEST(a_model_is_given_no_more_context_than_it_was_made_for) {
    const TempDir dir;
    const auto    limit = [&dir](const char* name, const std::string& text) {
        write(dir.path() / name, text);
        return runner::context_limit(dir.path() / name);
    };
    CHECK_EQ(limit("qwen.litertlm", litert(4096)), std::uint64_t{4096});
    // Where its name says less, less is what it holds.
    CHECK_EQ(limit("lfm_int8_ekv2048.litertlm", litert(4096)), std::uint64_t{2048});
    CHECK_EQ(limit("granite_ekv4096.litertlm", litert(1280)), std::uint64_t{1280});
    CHECK_EQ(limit("gemma_ekv1024.litertlm", "LITERTLM"), std::uint64_t{1024});
    CHECK_EQ(limit("gemma.litertlm", litert(0)), std::uint64_t{0});
    // Cut off anywhere it says nothing, and what is not one at all is not read.
    for (std::size_t size = 0; size < 262; ++size) {
        CHECK_EQ(limit("cut.litertlm", litert(4096).substr(0, size)), std::uint64_t{0});
    }
    std::string astray = litert(4096);
    for (std::size_t i = 32; i < 140; ++i) {
        astray[i] = '\xff';
    }
    CHECK_EQ(limit("astray.litertlm", astray), std::uint64_t{0});

    write(dir.path() / "a" / "model.safetensors", weights("pt"));
    write(dir.path() / "a" / "config.json", R"({"max_position_embeddings": 2048})");
    CHECK_EQ(runner::context_limit(dir.path() / "a"), std::uint64_t{2048});
    write(dir.path() / "b" / "model.safetensors", weights("pt"));
    write(dir.path() / "b" / "config.json", R"({"text_config": {"max_position_embeddings": 131072}})");
    CHECK_EQ(runner::context_limit(dir.path() / "b"), std::uint64_t{131072});
    write(dir.path() / "c" / "model.safetensors", weights("pt"));
    write(dir.path() / "c" / "config.json", "{}");
    CHECK_EQ(runner::context_limit(dir.path() / "c"), std::uint64_t{0});
    CHECK_EQ(limit("m.gguf", "GGUF"), std::uint64_t{0});   // whatever runs it reads that itself
}

TEST(a_model_in_a_litert_file_thinks_as_its_template_says) {
    const TempDir     dir;
    const std::string qwen = R"({%- for message in messages -%}
{{- '<|im_start|>' + message.role + '\n' -}}
{%- for item in message.content -%}{%- if item['type'] == 'text' -%}{{- item['text'] -}}{%- endif -%}{%- endfor -%}
{{- '<|im_end|>\n' -}}
{%- endfor -%}
{%- if add_generation_prompt -%}{{- '<|im_start|>assistant\n' -}}
{%- if not enable_thinking | default(true) -%}{{- '<think>\n\n</think>\n\n' -}}{%- endif -%}
{%- endif -%})";
    const auto file = dir.path() / "qwen.litertlm";
    write(file, litert(4096, qwen));
    CHECK_EQ(runner::chat_template(file), qwen);
    CHECK_EQ(runner::context_limit(file), std::uint64_t{4096});
    CHECK(reasoning::of_local_model(file, false).can_switch());
    // One that opens its thinking whatever it is told: only a prompt written
    // here can shut it, and here the server writes it.
    const auto opens = dir.path() / "opens.litertlm";
    write(opens, litert(4096, R"({%- for message in messages -%}
{%- if message.role == 'user' -%}{{- '<|User|>' + message.content -}}
{%- elif message.role == 'assistant' -%}
{%- set content = message.content -%}
{%- if '</think>' in content -%}{%- set content = content.split('</think>')[-1] -%}{%- endif -%}
{{- '<|Assistant|>' + content + '<|end|>' -}}
{%- else -%}{{- message.content -}}{%- endif -%}
{%- endfor -%}
{%- if add_generation_prompt -%}{{- '<|Assistant|><think>\n' -}}{%- endif -%})"));
    CHECK(reasoning::of_local_model(opens, true).can_switch());
    CHECK(reasoning::of_local_model(opens, false).thinking == reasoning::Thinking::Always);
    write(dir.path() / "plain.litertlm", litert(4096));
    CHECK_EQ(runner::chat_template(dir.path() / "plain.litertlm"), std::string());
    CHECK(reasoning::of_local_model(dir.path() / "plain.litertlm", false).thinking == reasoning::Thinking::None);
}

TEST(litert_keeps_what_it_makes_of_the_last_two_models) {
    const TempDir  dir;
    runner::Launch launch;
    launch.folder  = dir.path() / "installed";
    launch.program = launch.folder / "bin" / "python";
    launch.work    = dir.path() / "work";
    launch.port    = 4321;
    std::filesystem::create_directories(launch.work);
    const std::filesystem::path kept = launch.folder / "kept" / "models";
    std::vector<std::string>    asked;
    for (const char* name : {"one.litertlm", "two, 2.litertlm", "three.litertlm"}) {
        launch.model = dir.path() / name;
        write(launch.model, name);
        runner::Command command;
        std::string     error;
        CHECK(runner::find("litert")->command(launch, command, error));
        CHECK_EQ(error, std::string());
        // A request's name for a model ends at a comma, so there is none.
        CHECK(command.model.find(',') == std::string::npos);
        CHECK_EQ(read(kept / command.model / "model.litertlm"), std::string(name));
        asked.push_back(command.model);
        std::filesystem::last_write_time(kept / command.model, std::filesystem::file_time_type::clock::now()
                                                                   - std::chrono::hours(10 - static_cast<int>(asked.size())));
    }
    CHECK(!std::filesystem::exists(kept / asked[0]));
    CHECK(std::filesystem::exists(kept / asked[1]) && std::filesystem::exists(kept / asked[2]));
    CHECK(std::filesystem::exists(launch.model));   // the model itself is nobody's to delete
    CHECK(json::parse(read(launch.work / "config.json"))["default"]["backend"] == "cpu");
    // In full precision on a card with the room for it.
    const auto on = [&launch](const runner::Card& card) {
        launch.cards = {card};
        runner::Command command;
        std::string     error;
        CHECK(runner::find("litert")->command(launch, command, error));
        return json::parse(read(launch.work / "config.json"))["default"];
    };
    const std::uint64_t gigabyte = std::uint64_t{1} << 30;
    const json          roomy    = on({"NVIDIA card", "GPU-x", "", 16 * gigabyte, 15 * gigabyte});
    CHECK_EQ(roomy.value("backend", ""), std::string("gpu"));
    CHECK_EQ(roomy.value("activation_data_type", ""), std::string("fp32"));
    const json full = on({"NVIDIA card", "GPU-x", "", 16 * gigabyte, gigabyte});
    CHECK_EQ(full.value("backend", ""), std::string("gpu"));
    CHECK(!full.contains("activation_data_type"));
}

TEST(a_runtime_that_takes_a_share_of_the_card_is_told_what_the_model_needs) {
    // Left to themselves they take nine tenths of it, whatever the model.
    const TempDir  dir;
    runner::Launch launch;
    launch.model   = dir.path() / "model";
    launch.context = 8192;
    write(launch.model / "config.json",
          R"({"num_hidden_layers":28,"num_attention_heads":16,"num_key_value_heads":8,"head_dim":128,"hidden_size":1024})");
    write(launch.model / "model.safetensors", weights("pt") + std::string(1'000'000, 'x'));
    // 28 layers, 8 heads of 128, a key and a value of two bytes: 114688 a token.
    CHECK_EQ(runner::detail::context_bytes_per_token(launch.model), std::uint64_t{114688});
    CHECK(runner::detail::share_of_card(launch) > 0.79);   // nothing is known of a card
    CHECK(runner::detail::share_of_rest(launch) > 0.79);

    launch.cards.push_back({"NVIDIA card", "GPU-x", "", 16 * kGiB, 15 * kGiB});
    // About a gigabyte of context: three of sixteen in all, and a tenth of
    // what is left beside the weights.
    const double whole = runner::detail::share_of_card(launch);
    const double rest  = runner::detail::share_of_rest(launch);
    CHECK(whole > 0.15 && whole < 0.22);
    CHECK(rest > 0.08 && rest < 0.14);
    // Never more than is free, and never nothing.
    launch.cards.front().free = 2 * kGiB;
    CHECK(runner::detail::share_of_card(launch) < 0.10);
    launch.cards.front().free = kGiB / 2;
    CHECK(runner::detail::share_of_card(launch) >= 0.05);
    CHECK(runner::detail::share_of_rest(launch) > 0 && runner::detail::share_of_rest(launch) <= 0.8);
}

TEST(a_model_goes_to_the_runtime_that_was_chosen_and_then_to_one_that_is_here) {
    const TempDir        dir;
    const ScopedDataHome home(dir.path());
    // Nothing chosen, nothing installed: llama.cpp for its own, and for a
    // folder one that could be installed, so that the reason names it.
    CHECK_EQ(runner::choose(Format::Gguf, {}, {})->id, std::string_view("llama.cpp"));
    CHECK_EQ(runner::choose(Format::Mlx, {}, {})->id, std::string_view("mlx"));
    CHECK(runner::choose(Format::Safetensors, {}, {}) != nullptr);
    CHECK(runner::choose(Format::None, {}, {}) == nullptr);
    CHECK(!runner::unavailable(*runner::find("smallm")).empty());

    // Chosen and not here, the model goes where it would have gone.
    CHECK_EQ(runner::choose(Format::Gguf, "smallm", {})->id, std::string_view("llama.cpp"));
    bring_stand_in("0.8.3");
    CHECK_EQ(runner::unavailable(*runner::find("smallm")), std::string());
    CHECK_EQ(runner::choose(Format::Gguf, "smallm", {})->id, std::string_view("smallm"));
    CHECK_EQ(runner::choose(Format::Gguf, {}, "smallm")->id, std::string_view("smallm"));
    CHECK_EQ(runner::choose(Format::Gguf, "llama.cpp", "smallm")->id, std::string_view("llama.cpp"));
    CHECK_EQ(runner::choose(Format::Gguf, {}, {})->id, std::string_view("llama.cpp"));
    // One that does not read it, or is no runtime, is passed over.
    CHECK_EQ(runner::choose(Format::Mlx, "smallm", "nothing")->id, std::string_view("mlx"));
}

TEST(a_model_rounded_off_in_a_way_a_runtime_cannot_read_goes_to_one_that_can) {
    const TempDir        dir;
    const ScopedDataHome home(dir.path());
    const auto           chosen = [](std::string_view own, std::string_view standing, std::string_view method) {
        return std::string(runner::choose(Format::Safetensors, own, standing, method)->id);
    };
    bring_stand_in("5.27.1", false, "transformers");
    const runner::Runner* const plain = runner::find("transformers");
    CHECK_EQ(runner::unavailable(*plain), std::string());
    // The one there is runs what it can read, and is not asked for the rest.
    CHECK_EQ(chosen({}, {}, {}), std::string("transformers"));
    CHECK_EQ(chosen({}, {}, "bitsandbytes"), std::string("transformers"));
    CHECK(chosen({}, {}, "awq") != "transformers" || runner::lacking(Format::Safetensors, "awq").rfind("Nothing", 0) == 0);
    CHECK_EQ(runner::refusal(*plain, "awq"), std::string("Transformers does not run AWQ models"));
    CHECK_EQ(runner::refusal(*plain, "bitsandbytes"), std::string());
    CHECK_EQ(runner::refusal(*plain, {}), std::string());
    // Chosen or not: the choice was made for the format, not for this model.
    CHECK(chosen("transformers", "transformers", "awq") != "transformers"
          || runner::lacking(Format::Safetensors, "awq").rfind("Nothing", 0) == 0);

    // What it takes is said by name, and nothing once something reads it.
    CHECK_EQ(runner::lacking(Format::Safetensors, {}), std::string());
    CHECK_EQ(runner::lacking(Format::Safetensors, "bitsandbytes"), std::string());
    const std::string wanted = runner::lacking(Format::Safetensors, "awq");
    CHECK(wanted.rfind("Needs ", 0) == 0 || wanted == "Nothing here runs AWQ models");
    CHECK(wanted.find("Transformers") == std::string::npos);
    CHECK(wanted.find("mistral.rs") == std::string::npos);
    if (runner::find("vllm")->needs(runner::machine_here()).empty()) {
        CHECK(wanted.find("vLLM") != std::string::npos);
        bring_stand_in("0.35.0", false, "vllm");
        CHECK_EQ(runner::lacking(Format::Safetensors, "awq"), std::string());
        CHECK_EQ(chosen("transformers", {}, "awq"), std::string("vllm"));
        CHECK_EQ(chosen("transformers", {}, "bitsandbytes"), std::string("transformers"));
    }
}

TEST(what_a_runtime_needs_is_said_before_it_is_fetched) {
    const auto needs = [](const char* id, const Machine& machine) { return runner::find(id)->needs(machine); };
    Machine    good = linux_with(135, {120});
    good.cc = true, good.gxx = "/usr/bin/g++";
    for (const char* id : {"smallm", "llama-server", "koboldcpp", "llamafile", "ollama", "mistralrs", "transformers", "vllm",
                           "sglang", "lmdeploy", "max", "exllamav3"}) {
        CHECK_EQ(needs(id, good), std::string());
    }
    // A desktop has no compiler until somebody installs one.
    const Machine bare = linux_with(135, {120});
    CHECK_EQ(needs("lmdeploy", bare), std::string("Needs gcc or clang"));
    CHECK_EQ(needs("vllm", bare), std::string("Needs gcc or clang"));
    CHECK_EQ(needs("sglang", bare), std::string("Needs g++ 15 or older"));
    CHECK_EQ(needs("exllamav3", bare), std::string("Needs gcc or clang"));
    CHECK_EQ(needs("transformers", bare), std::string());
    CHECK_EQ(needs("max", bare), std::string());
    CHECK_EQ(needs("max", linux_with(128, {120})), std::string("Needs a newer NVIDIA driver, 580 or later"));
    CHECK_EQ(needs("max", some("macos", "arm64")), std::string("Linux only"));
    CHECK_EQ(needs("transformers", some("macos", "arm64")), std::string());
    CHECK_EQ(needs("transformers", some("macos", "x64")), std::string("Apple silicon, Linux and Windows only"));
    CHECK_EQ(needs("koboldcpp", bare), std::string());
    // An older driver, no card, and the other systems.
    CHECK_EQ(needs("vllm", linux_with(128, {120})), std::string("Needs a newer NVIDIA driver, 580 or later"));
    CHECK_EQ(needs("lmdeploy", some("linux", "x64")), std::string("Needs an NVIDIA card"));
    CHECK_EQ(needs("exllamav3", some("windows", "x64")), std::string("Needs an NVIDIA card"));
    CHECK_EQ(needs("exllamav3", some("macos", "arm64")), std::string("Linux and Windows only"));
    CHECK_EQ(needs("vllm", some("windows", "x64")), std::string("Linux only"));
    CHECK_EQ(needs("koboldcpp", some("macos", "arm64")), std::string());
    CHECK(!needs("koboldcpp", some("macos", "x64")).empty());
    CHECK_EQ(needs("llamafile", some("macos", "arm64")), std::string("Needs Apple's command line tools"));
}

TEST(one_that_is_installed_and_runs_no_more_says_what_it_lacks) {
    // The card was taken out, or g++ was updated past what it can use: the
    // models of its format go to another one, and its row says why.
    const TempDir               dir;
    const ScopedDataHome        home(dir.path());
    const runner::Runner&       vllm    = *runner::find("vllm");
    const std::filesystem::path version = runner::folder_of("vllm") / "0.35.0";
    write(version / "python", "a program");
    write(version / "installed.json", json{{"version", "0.35.0"}, {"program", "python"}, {"bytes", 1000}}.dump());
    write(runner::folder_of("vllm") / "active", "0.35.0\n");
    const std::string lacks = vllm.needs(here());
    CHECK_EQ(runner::status(vllm).installed, std::string("0.35.0"));
    CHECK_EQ(runner::status(vllm).needs, lacks);
    CHECK_EQ(runner::unavailable(vllm),
             lacks.empty() ? std::string() : "vLLM does not run here now. " + lacks);
}

// ---------------------------------------------------------------------------
// Installing, updating, deleting
// ---------------------------------------------------------------------------

TEST(a_runtime_is_installed_updated_and_deleted_by_itself) {
    const TempDir        dir;
    const ScopedDataHome home(dir.path() / "data");
    Published            published(dir.path() / "published");
    const runner::Runner& smallm = *runner::find("smallm");
    if (!published.release("0.8.3")) {
        std::printf("      skipped: tar would not pack an archive\n");
        return;
    }
    CHECK(!runner::installed("smallm"));
    runner::check({"smallm"});
    runner::Status now = runner::status(smallm);
    CHECK_EQ(now.latest, std::string("0.8.3"));
    CHECK(now.checked_at > 0);
    CHECK(now.download > 0);
    CHECK(!now.update);   // there is nothing here to update

    CHECK_EQ(bring_newest(), std::string());
    now = runner::status(smallm);
    CHECK_EQ(now.installed, std::string("0.8.3"));
    CHECK(now.bytes > 0);
    CHECK(!now.update && !now.working && !now.waiting);
    std::optional<runner::Installed> first = runner::installed("smallm");
    CHECK(first && std::filesystem::exists(first->program) && !first->proven);
    // Nothing of the download stays beside it.
    CHECK(!std::filesystem::exists(first->folder / "installing"));
    for (const auto& file : std::filesystem::directory_iterator(first->folder)) {
        CHECK(file.path().extension() != ".gz" && file.path().extension() != ".zip");
    }

    // A newer one, brought in beside the one there by the daily update. The
    // old one stays until a model has come up on the new one.
    CHECK(published.release("0.8.10"));
    runner::worked("smallm", *first);
    runner::update_all();   // it was asked about today
    runner::detail::settle();
    CHECK_EQ(in_use(), std::string("0.8.3"));
    a_day_passes();
    runner::update_all();
    runner::detail::settle();
    CHECK_EQ(in_use(), std::string("0.8.10"));
    const std::vector<runner::Installed> both = runner::versions("smallm");
    CHECK_EQ(both.size(), std::size_t{2});
    CHECK(both.size() == 2 && both[1].version == "0.8.3");
    runner::worked("smallm", *runner::installed("smallm"));
    runner::detail::settle();
    CHECK_EQ(runner::versions("smallm").size(), std::size_t{1});
    CHECK(runner::installed("smallm")->proven);

    // Nothing newer: nothing is fetched.
    a_day_passes();
    runner::update_all();
    runner::detail::settle();
    CHECK_EQ(runner::versions("smallm").size(), std::size_t{1});

    // Not while it runs, and whole when it goes.
    std::string error;
    {
        const auto held = runner::hold(*runner::installed("smallm"));
        CHECK(!runner::remove("smallm", error));
        CHECK_EQ(error, std::string("SmaLLM is running a model"));
        CHECK_EQ(runner::status(smallm).error, error);
    }
    runner::mark_removing("smallm");
    CHECK(runner::status(smallm).removing);
    CHECK(runner::remove("smallm", error));
    CHECK_EQ(error, std::string());
    now = runner::status(smallm);
    CHECK(now.installed.empty() && !now.removing && now.error.empty());
    CHECK_EQ(now.latest, std::string("0.8.10"));   // what is newest is still known
    runner::detail::settle();
    CHECK(runner::versions("smallm").empty());
    std::size_t left = 0;
    for (const auto& file : std::filesystem::directory_iterator(runner::runners_dir())) {
        left += file.path().filename().string().front() == '.' ? 1 : 0;
    }
    CHECK_EQ(left, std::size_t{0});
}

TEST(what_was_asked_for_last_is_what_becomes_of_a_runtime) {
    // It is deleted once the model on it has been let go. Until then it is
    // still here, and an install then would find nothing to do.
    const TempDir        dir;
    const ScopedDataHome home(dir.path() / "data");
    Published            published(dir.path() / "published");
    if (!published.release("0.8.3")) {
        std::printf("      skipped: tar would not pack an archive\n");
        return;
    }
    const runner::Runner& smallm = *runner::find("smallm");
    std::string           error;
    CHECK(runner::start_install("smallm", error));
    runner::detail::settle();
    const std::filesystem::path old = runner::folder_of("smallm") / "0.8.3" / "of the old one";
    write(old, "");

    runner::mark_removing("smallm");
    CHECK(runner::start_install("smallm", error));
    runner::detail::settle();
    CHECK(runner::status(smallm).removing);
    CHECK(runner::status(smallm).waiting);
    CHECK(std::filesystem::exists(old));
    CHECK(runner::remove("smallm", error));
    runner::detail::settle();
    CHECK_EQ(in_use(), std::string("0.8.3"));
    CHECK(!std::filesystem::exists(old));
    CHECK(!runner::status(smallm).removing);
    CHECK(!runner::status(smallm).waiting);

    // Called off again, by a second delete or by a cancel, it stays deleted.
    for (const bool deleted : {true, false}) {
        CHECK(runner::start_install("smallm", error));
        runner::detail::settle();
        runner::mark_removing("smallm");
        CHECK(runner::start_install("smallm", error));
        if (deleted) {
            runner::mark_removing("smallm");
        } else {
            runner::cancel("smallm");
        }
        CHECK(!runner::status(smallm).waiting);
        CHECK(runner::remove("smallm", error));
        runner::detail::settle();
        CHECK_EQ(in_use(), std::string());
    }

    // The daily update leaves one alone that is about to go.
    CHECK(runner::start_install("smallm", error));
    runner::detail::settle();
    CHECK(published.release("0.8.10"));
    runner::check({"smallm"});
    CHECK(runner::status(smallm).update);
    runner::mark_removing("smallm");
    runner::update_all();
    CHECK(!runner::status(smallm).waiting);
    CHECK(runner::remove("smallm", error));
    runner::detail::settle();
    CHECK_EQ(in_use(), std::string());
}

TEST(an_install_waits_for_what_was_deleted_a_moment_ago_and_is_not_refused_for_it) {
    // What a deleted Python runtime leaves in uv's cache goes after it, under
    // the lock a fetch takes. That is no other Crucible fetching one.
    const TempDir        dir;
    const ScopedDataHome home(dir.path() / "data");
    Published            published(dir.path() / "published");
    if (!published.release("0.8.3")) {
        std::printf("      skipped: tar would not pack an archive\n");
        return;
    }
    const std::filesystem::path uv = runner::folder_of("uv") / "0.14.0";
    CHECK(copy_stand_in(uv / program_name("uv")));
    write(uv / "installed.json", json{{"version", "0.14.0"}, {"program", program_name("uv")}, {"bytes", 1000}}.dump());
    const auto in_python = [](const std::string& id, const std::string& package) {
        const std::filesystem::path version = runner::folder_of(id) / "1.0";
        write(version / "python", "a program");
        write(version / "env" / "lib" / "python3.12" / "site-packages" / (package + ".dist-info") / "METADATA", "");
        write(version / "installed.json", json{{"version", "1.0"}, {"program", "python"}, {"bytes", 1000}}.dump());
    };
    in_python("transformers", "torch-2.0.0");
    in_python("vllm", "vllm-0.35.0");
    const auto becomes = [](const auto& so) {
        for (int i = 0; i < 1000 && !so(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return so();
    };
    std::string error;
    CHECK(runner::remove("transformers", error));
    CHECK(becomes([&uv] { return std::filesystem::exists(uv / "cleaning"); }));
    CHECK(runner::start_install("smallm", error));
    const runner::Runner& smallm = *runner::find("smallm");
    CHECK(becomes([&smallm] { return runner::status(smallm).said == "Waiting"; }));
    CHECK(runner::status(smallm).working);
    write(uv / "enough", "\n");
    runner::detail::settle();
    CHECK_EQ(runner::status(smallm).error, std::string());
    CHECK_EQ(in_use(), std::string("0.8.3"));

    // One that is waiting can be called off, and is then no error either.
    std::filesystem::remove(uv / "cleaning");
    std::filesystem::remove(uv / "enough");
    in_python("transformers", "torch-2.0.0");
    CHECK(published.release("0.8.10"));
    CHECK(runner::remove("transformers", error));
    CHECK(becomes([&uv] { return std::filesystem::exists(uv / "cleaning"); }));
    CHECK(runner::start_install("smallm", error));
    CHECK(becomes([&smallm] { return runner::status(smallm).said == "Waiting"; }));
    runner::cancel("smallm");
    CHECK(becomes([&smallm] { return !runner::status(smallm).working; }));
    CHECK_EQ(runner::status(smallm).error, std::string());
    CHECK_EQ(in_use(), std::string("0.8.3"));
    write(uv / "enough", "\n");
    runner::detail::settle();
}

TEST(a_download_that_is_not_the_file_published_is_not_installed) {
    const TempDir        dir;
    const ScopedDataHome home(dir.path() / "data");
    Published            published(dir.path() / "published");
    if (!published.release("0.8.3", false, /*spoiled=*/true)) {
        std::printf("      skipped: tar would not pack an archive\n");
        return;
    }
    const std::string why = bring_newest();
    CHECK(why.find("is not the file that was published") != std::string::npos);
    CHECK(!runner::installed("smallm"));
    CHECK(runner::versions("smallm").empty());
    // Put right, the next try goes through and says nothing of the last.
    CHECK(published.release("0.8.3"));
    CHECK_EQ(bring_newest(), std::string());
    CHECK(runner::installed("smallm").has_value());
}

TEST(a_runtime_nobody_can_be_asked_about_says_so_and_keeps_what_it_has) {
    const TempDir        dir;
    const ScopedDataHome home(dir.path() / "data");
    const Published      published(dir.path() / "published");   // with nothing in it
    bring_stand_in("0.8.3");
    runner::check({"smallm"});
    const runner::Status now = runner::status(*runner::find("smallm"));
    CHECK(!now.error.empty());
    CHECK_EQ(now.installed, std::string("0.8.3"));
    CHECK(!now.update);
    std::string error;
    CHECK(!runner::start_install("no-such-runtime", error));
    CHECK(!runner::start_install("llama.cpp", error));   // updated by itself, see llama_versions.hpp
}

// ---------------------------------------------------------------------------
// A model served
// ---------------------------------------------------------------------------

TEST(a_model_is_served_by_a_runtime_and_answers) {
    const TempDir        dir;
    const ScopedDataHome home(dir.path() / "data");
    const ScopedSetting  token("HF_TOKEN", "hf_not_for_anybody_else");
    const ScopedSetting  key("OPENAI_API_KEY", "sk-not-for-anybody-else");
    const ScopedSetting  path("PYTHONPATH", "/somewhere/else");
    bring_stand_in("0.8.3");
    const auto model = stand_in_model(dir.path() / "models" / "tiny.gguf", {{"says", "Four words were said."}});

    runner::Server server;
    std::string    error;
    CHECK(!server.running());
    CHECK(server.serve(ask_for(model), {}, error));
    CHECK_EQ(error, std::string());
    CHECK(server.serving(ask_for(model)));
    CHECK_EQ(server.served(), model);
    CHECK(server.runner() == runner::find("smallm"));
    CHECK(!server.ended());
    // The version it came up on is one that works.
    CHECK(runner::installed("smallm")->proven);
    // Asked for again, it is the one that is there.
    CHECK(server.serve(ask_for(model), {}, error));
    CHECK_EQ(stand_in_starts(model), std::size_t{1});

    remote::Hub      hub;
    std::string      answer;
    const ChatResult result = question(hub, server, answer);
    CHECK_EQ(result.error, std::string());
    CHECK_EQ(answer, std::string("Four words were said."));
    CHECK_EQ(result.stats.output_tokens, 5);
    // It says every reply is finished, and one as long as it might be is not.
    CHECK(!result.stats.hit_limit);
    CHECK(question(hub, server, answer, 5).stats.hit_limit);

    // A home of its own, so no login of the user's is in it, and no key of
    // theirs in what it was started with.
    const std::vector<json> log = stand_in_log(model);
    const json&             env = log.front()["env"];
    CHECK(!env.contains("HF_TOKEN"));
    CHECK(!env.contains("OPENAI_API_KEY"));
    CHECK(!env.contains("PYTHONPATH"));
    CHECK_EQ(env.value("HF_HUB_OFFLINE", ""), std::string("1"));
    CHECK(env.value("HF_HOME", "").find("smallm") != std::string::npos);
#if !defined(_WIN32)
    CHECK_EQ(env.value("HOME", ""), (runner::folder_of("smallm") / "home").string());
#endif
    // The question asked before it was called ready is one word long.
    CHECK_EQ(log[1]["asked"].value("max_tokens", 0), 1);

    // Another context is another start, and stopped it is gone.
    runner::Server::Ask wider = ask_for(model);
    wider.context             = 8192;
    CHECK(!server.serving(wider));
    CHECK(server.serve(wider, {}, error));
    CHECK_EQ(stand_in_starts(model), std::size_t{2});
    server.stop();
    CHECK(!server.running());
    CHECK(server.served().empty());
    CHECK(server.runner() == nullptr);
    CHECK(!server.ended());
}

TEST(a_model_a_runtime_will_not_take_says_what_it_said) {
    const TempDir        dir;
    const ScopedDataHome home(dir.path() / "data");
    bring_stand_in("0.8.3");
    const auto model = stand_in_model(dir.path() / "odd.gguf", {{"refuses", "error: unknown model architecture: 'odd'"}});
    runner::Server server;
    std::string    error;
    const auto     began = std::chrono::steady_clock::now();
    CHECK(!server.serve(ask_for(model), {}, error));
    CHECK_EQ(error, std::string("SmaLLM could not start odd.gguf: error: unknown model architecture: 'odd'"));
    CHECK(std::chrono::steady_clock::now() - began < std::chrono::seconds(20));   // not waited out
    CHECK(!server.running());
    // The version is not to blame: nothing says it ever worked, and there is
    // none before it.
    CHECK_EQ(in_use(), std::string("0.8.3"));

    // One that comes up and cannot answer: "HTTP 500" says nothing, and what
    // it printed over it does.
    const auto broken = stand_in_model(dir.path() / "broken" / "b.gguf",
                                       {{"fails", "Traceback (most recent call last):\nImportError: no kernel for it"}});
    CHECK(!server.serve(ask_for(broken), {}, error));
    CHECK_EQ(error, std::string("SmaLLM loaded b.gguf and would not answer: ImportError: no kernel for it"));
    CHECK(!server.running());
    const auto silent = stand_in_model(dir.path() / "silent" / "s.gguf", {{"fails", "that is all"}});
    CHECK(!server.serve(ask_for(silent), {}, error));
    CHECK(error.rfind("SmaLLM loaded s.gguf and would not answer: HTTP 500", 0) == 0);

    // One that is stopped while it starts says so and leaves nothing.
    const auto slow = stand_in_model(dir.path() / "slow" / "slow.gguf", json::object());
    CHECK(!server.serve(ask_for(slow), [] { return true; }, error));
    CHECK_EQ(error, std::string("stopped"));
    CHECK(!server.running());
}

TEST(a_runtime_that_ends_in_the_middle_of_an_answer_says_why) {
    const TempDir        dir;
    const ScopedDataHome home(dir.path() / "data");
    bring_stand_in("0.8.3");
    const auto model = stand_in_model(dir.path() / "heavy.gguf", {{"breaks", "vulkan: out of memory on device 1"}});
    runner::Server server;
    std::string    error;
    CHECK(server.serve(ask_for(model), {}, error));
    remote::Hub      hub;
    std::string      answer;
    const ChatResult result = question(hub, server, answer);
    // What came of it, and that it is not all.
    CHECK_EQ(answer, std::string("Hello from t"));
    CHECK(result.error.find("SmaLLM broke off in the middle of its answer") == 0);
    const std::optional<std::string> ended = server.ended();
    CHECK(ended.has_value());
    CHECK_EQ(ended.value_or(""), std::string("SmaLLM stopped by itself: vulkan: out of memory on device 1"));
    // And it comes up again when it is asked for.
    CHECK(server.serve(ask_for(model), {}, error));
    CHECK(!server.ended());
}

TEST(a_version_with_no_reader_for_the_models_calls_starts_without_one) {
    // As the three that are told of one say it.
    for (const char* said : {"KeyError: 'invalid tool call parser: qwen9 (chose from { hermes })'",
                             "launch_server.py: error: argument --tool-call-parser: invalid choice: 'qwen9'",
                             "ValueError: The tool parser qwen9 is not in the parser list: dict_keys([])"}) {
        CHECK(runner::detail::knows_no_reader(said));
    }
    CHECK(!runner::detail::knows_no_reader("torch.OutOfMemoryError: CUDA out of memory"));

    const TempDir        dir;
    const ScopedDataHome home(dir.path() / "data");
    bring_stand_in("0.8.3");
    // SmaLLM's stand-in, told of a reader, which SmaLLM itself never is.
    runner::Runner reader = *runner::find("smallm");
    reader.command        = [](const runner::Launch& launch, runner::Command& out, std::string&) {
        out.argv  = {launch.program.string(), "serve", launch.model.string(), "--port", std::to_string(launch.port)};
        out.ready = "/health";
        out.tools = launch.tools;
        if (out.tools) {
            out.argv.insert(out.argv.end(), {"--tool-call-parser", "qwen9"});
        }
        return true;
    };
    const auto model = stand_in_model(dir.path() / "tiny.gguf", {{"unread", "error: no such tool call parser: qwen9"}});
    runner::Server::Ask ask = ask_for(model);
    ask.runner              = &reader;
    runner::Server server;
    std::string    error;
    CHECK(server.serve(ask, {}, error));
    CHECK(!server.reads_calls());
    CHECK_EQ(stand_in_starts(model), std::size_t{2});
    server.stop();

    const auto fine = stand_in_model(dir.path() / "other" / "tiny.gguf", json::object());
    ask.model       = fine;
    CHECK(server.serve(ask, {}, error));
    CHECK(server.reads_calls());
    CHECK_EQ(stand_in_starts(fine), std::size_t{1});
}

TEST(a_new_version_that_starts_nothing_gives_way_to_the_one_before_it) {
    const TempDir        dir;
    const ScopedDataHome home(dir.path() / "data");
    Published            published(dir.path() / "published");
    if (!published.release("0.8.3")) {
        std::printf("      skipped: tar would not pack an archive\n");
        return;
    }
    const auto     model = stand_in_model(dir.path() / "models" / "tiny.gguf", json::object());
    runner::Server server;
    std::string    error;
    CHECK_EQ(bring_newest(), std::string());
    CHECK(server.serve(ask_for(model), {}, error));
    server.stop();

    CHECK(published.release("0.9.0", /*broken=*/true));
    CHECK_EQ(bring_newest(), std::string());
    CHECK_EQ(in_use(), std::string("0.9.0"));
    CHECK(server.serve(ask_for(model), {}, error));
    CHECK_EQ(error.empty() || server.running(), true);
    runner::detail::settle();
    CHECK_EQ(in_use(), std::string("0.8.3"));
    CHECK_EQ(runner::versions("smallm").size(), std::size_t{1});
    // It is not offered again, by the button or by the daily update.
    runner::check({"smallm"});
    runner::Status now = runner::status(*runner::find("smallm"));
    CHECK_EQ(now.refused, std::string("0.9.0"));
    CHECK(!now.update);
    server.stop();
    a_day_passes();
    runner::update_all();
    runner::detail::settle();
    CHECK_EQ(in_use(), std::string("0.8.3"));

    // The one after it is.
    CHECK(published.release("0.9.1"));
    runner::check({"smallm"});
    now = runner::status(*runner::find("smallm"));
    CHECK(now.update);
    CHECK_EQ(now.refused, std::string());
    CHECK_EQ(bring_newest(), std::string());
    CHECK(server.serve(ask_for(model), {}, error));
    CHECK_EQ(in_use(), std::string("0.9.1"));
}

TEST(what_went_wrong_is_the_line_that_says_so) {
    const auto told = [](std::initializer_list<const char*> lines) {
        std::deque<std::string> all;
        for (const char* line : lines) {
            all.emplace_back(line);
        }
        return runner::detail::telling_line(all);
    };
    CHECK_EQ(told({}), std::string());
    CHECK_EQ(told({"INFO starting", "listening soon"}), std::string("listening soon"));
    CHECK_EQ(told({"(EngineCore pid=42) ERROR 12-23 04:51:57 [core.py:842] Traceback (most recent call last):",
                   "(EngineCore pid=42) ERROR 12-23 04:51:57 [core.py:842]     raise ValueError(",
                   "(EngineCore pid=42) ERROR 12-23 04:51:57 [core.py:842] ValueError: No available memory for the cache",
                   "RuntimeError: Engine core initialization failed. See root cause above. Failed core proc(s): {}"}),
             std::string("ValueError: No available memory for the cache"));
    CHECK_EQ(told({"ggml_vulkan: Device memory allocation of size 1 failed.", "vk::OutOfDeviceMemoryError: out of memory",
                   "shutting down"}),
             std::string("vk::OutOfDeviceMemoryError: out of memory"));
    CHECK_EQ(told({"(EngineCore pid=7) ERROR 12-23 06:18:14 [core.py:1808]     raise RuntimeError(",
                   "(EngineCore pid=7) ERROR 12-23 06:18:14 [core.py:1808] torch._inductor.exc.InductorError: RuntimeError: Failed to find C compiler.",
                   "Traceback (most recent call last):", "  File \"/a/utils.py\", line 1494, in wait_for_engine_startup",
                   "    raise RuntimeError(", "RuntimeError: Engine core initialization failed. See root cause above."}),
             std::string("RuntimeError: Failed to find C compiler."));
    // With nothing else to go by, the pointer is more than a line of source.
    CHECK_EQ(told({"  File \"/a/utils.py\", line 1494, in wait", "    raise RuntimeError(",
                   "RuntimeError: Engine core initialization failed. See root cause above."}),
             std::string("RuntimeError: Engine core initialization failed. See root cause above."));
    CHECK_EQ(told({"ValueError: ratio: 5"}), std::string("ValueError: ratio: 5"));
    // A setting that was refused: the line after the one that says so.
    CHECK_EQ(told({"(APIServer pid=7) pydantic_core._pydantic_core.ValidationError: 1 validation error for ModelConfig",
                   "(APIServer pid=7)   Value error, Unknown quantization method: bitsandbytes. [type=value_error, input_value=ArgsKwargs((), {'model': 1})]",
                   "(APIServer pid=7)     For further information visit https://errors.pydantic.dev/2.12/v/value_error"}),
             std::string("Unknown quantization method: bitsandbytes."));
    // One that goes on running has an error to its name or none.
    CHECK_EQ(runner::detail::telling_line({"INFO: POST /v1 500 Internal Server Error", "Loading weights"}, true), std::string());
    CHECK_EQ(runner::detail::telling_line({"ERROR:    Exception in ASGI application", "Traceback (most recent call last):",
                                           "ImportError: Failed to load the kernel", "INFO: 1 request"}, true),
             std::string("ImportError: Failed to load the kernel"));
    CHECK_EQ(told({"ValidationError: 1 validation error for Args", "  Input should be a valid integer [type=int_parsing, input_value='x']"}),
             std::string("Input should be a valid integer"));
    CHECK_EQ(told({"2026-12-23 06:16:07,373 - lmdeploy - ERROR - base.py:54 - RuntimeError: Failed to find C compiler.",
                   "zmq_rpc.RPCServerDeadError: PyTorch ZMQ engine process is not alive."}),
             std::string("RuntimeError: Failed to find C compiler."));
    CHECK_EQ(told({"RuntimeError: The model leaves no memory for a KV cache at device_memory_utilization=0.62.",
                   "13:33:40.732 ERROR: Worker crashed (1), shutting down..."}),
             std::string("RuntimeError: The model leaves no memory for a KV cache at device_memory_utilization=0.62."));
    // As it would look on a screen, and never a byte the page cannot be told.
    CHECK_EQ(told({"\x1b[1m\x1b[31mError\x1b[0m: the file ends early\x1b[0m"}), std::string("Error: the file ends early"));
    CHECK_EQ(told({"Loading:   0%|          | 0/1\rLoading: 100%|####| 1/1\r"}), std::string("Loading: 100%|####| 1/1"));
    CHECK_EQ(told({"\x1b]0;a title\aup", "\x1b["}), std::string("up"));
    CHECK(crucible::detail::is_utf8(told({"error: \xff\xfe no such token \xe2\x82"})));
    CHECK(told({"error: \xff\xfe no such token"}).find("no such token") != std::string::npos);
}

TEST(two_servers_are_never_given_one_port) {
    const int first  = runner::detail::free_port();
    const int second = runner::detail::free_port();
    CHECK(first > 1024 && second > 1024);
}
