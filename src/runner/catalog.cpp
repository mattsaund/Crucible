// SPDX-License-Identifier: MIT
#include "crucible/runner/catalog.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <system_error>

#include <nlohmann/json.hpp>

#include "crucible/runner/ollama.hpp"
#include "crucible/util/format.hpp"
#include "crucible/util/log.hpp"
#include "crucible/util/subprocess.hpp"

namespace crucible::runner::embedded {

// The server around OpenVINO, which is a library: scripts/openvino/serve.py.
extern const unsigned char kOpenVinoServePy[];
extern const unsigned int  kOpenVinoServePy_size;

}  // namespace crucible::runner::embedded

namespace crucible::runner {
namespace {

using json  = nlohmann::json;
using Names = std::vector<std::string>;
namespace fs = std::filesystem;

// --- which machines ---------------------------------------------------------

std::string runs_anywhere(const Machine&) { return {}; }

/// PyTorch has no build for a Mac with an Intel processor.
std::string needs_torch(const Machine& machine) {
    return machine.macos() && !machine.arm64() ? "Apple silicon, Linux and Windows only" : std::string();
}

/// Google has no build for one either.
std::string needs_litert(const Machine& machine) {
    return machine.macos() && !machine.arm64() ? "Apple silicon, Linux and Windows only" : std::string();
}

/// Intel's, and made for processors like its own.
std::string needs_openvino(const Machine& machine) {
    return machine.macos() || !machine.x64() ? "Linux and Windows on x86 only" : std::string();
}

/// CUDA 13's wheels, which is what the Python runtimes publish now.
std::string needs_cuda13(const Machine& machine) {
    if (machine.nvidia.empty()) {
        return "Needs an NVIDIA card";
    }
    if (machine.cuda > 0 && machine.cuda < 130) {
        return "Needs a newer NVIDIA driver, 580 or later";
    }
    return {};
}

std::string linux_with_cuda(const Machine& machine) {
    return machine.linux() ? needs_cuda13(machine) : "Linux only";
}

/// vLLM and LMDeploy compile kernels here, as ExLlamaV3 does, and bring all
/// they need for that but a C compiler.
std::string linux_with_cuda_and_cc(const Machine& machine) {
    const std::string first = linux_with_cuda(machine);
    return !first.empty() ? first : machine.cc ? std::string() : "Needs gcc or clang";
}

/// SGLang compiles kernels for the card as it first runs them. It brings
/// NVIDIA's compiler, which needs one for the rest of the code.
std::string needs_sglang(const Machine& machine) {
    const std::string first = linux_with_cuda(machine);
    return !first.empty() ? first : machine.gxx.empty() ? "Needs g++ 15 or older" : std::string();
}

/// MAX runs on the first card the driver lists and on ones like it: see
/// max_uses. That one may be hidden from this program.
std::string needs_max(const Machine& machine) {
    const std::string first = linux_with_cuda(machine);
    const bool        any   = std::any_of(machine.nvidia.begin(), machine.nvidia.end(), [&machine](const NvidiaCard& one) {
        return one.capability == machine.first_capability;
    });
    return !first.empty() ? first : any ? std::string() : "Needs the first of the NVIDIA cards";
}

/// One file for every system starts, on a Mac, by compiling the part of
/// itself that starts it.
std::string needs_llamafile(const Machine& machine) {
    return machine.macos() && !machine.mac_tools ? "Needs Apple's command line tools" : std::string();
}

// --- which files of a release ------------------------------------------------

bool starts(std::string_view text, std::string_view with) { return text.substr(0, with.size()) == with; }

bool ends(std::string_view text, std::string_view with) {
    return text.size() >= with.size() && text.substr(text.size() - with.size()) == with;
}

/// The first of `wanted` that is in `names`, alone.
Names first_of(const Names& names, const Names& wanted) {
    for (const std::string& one : wanted) {
        if (std::find(names.begin(), names.end(), one) != names.end()) {
            return {one};
        }
    }
    return {};
}

/// "x86_64-unknown-linux-gnu": what Rust's programs call this machine.
std::string triple(const Machine& machine) {
    const std::string arch = machine.arm64() ? "aarch64" : "x86_64";
    return arch + (machine.macos() ? "-apple-darwin" : machine.windows() ? "-pc-windows-msvc" : "-unknown-linux-gnu");
}

Names pick_by_triple(const Names& names, const Machine& machine, const std::string& program) {
    return first_of(names, {program + "-" + triple(machine) + (machine.windows() ? ".zip" : ".tar.gz")});
}

Names pick_smallm(const Machine& machine, const Names& names) { return pick_by_triple(names, machine, "smallm"); }

Names pick_uv(const Machine& machine, const Names& names) { return pick_by_triple(names, machine, "uv"); }

/// llama.cpp's own builds: "llama-b13368-bin-ubuntu-vulkan-x64.tar.gz". For
/// an NVIDIA card, the one for the newest CUDA its driver runs, and the CUDA
/// libraries that go with it, which are an archive of their own.
Names pick_llama_server(const Machine& machine, const Names& names) {
    const std::string arch = machine.arm64() ? "-arm64" : "-x64";
    const std::string tail = arch + (machine.windows() ? ".zip" : ".tar.gz");
    const std::string system = machine.macos() ? "-bin-macos" : machine.windows() ? "-bin-win" : "-bin-ubuntu";
    const auto        build  = [&](const std::string& kind) -> std::string {
        for (const std::string& name : names) {
            if (starts(name, "llama-") && ends(name, system + kind + tail)) {
                return name;
            }
        }
        return {};
    };
    if (machine.macos()) {
        const std::string name = build("");
        return name.empty() ? Names{} : Names{name};
    }
    if (machine.cuda > 0) {
        // "...-cuda-13.5-x64...", the most this driver runs.
        std::string best;
        int         most = 0;
        for (const std::string& name : names) {
            const std::size_t at = name.find(system + "-cuda-");
            if (!starts(name, "llama-") || at == std::string::npos || !ends(name, tail)) {
                continue;
            }
            int major = 0;
            int minor = 0;
            if (std::sscanf(name.c_str() + at + system.size() + 6, "%d.%d", &major, &minor) != 2) {
                continue;
            }
            if (const int cuda = major * 10 + minor; cuda <= machine.cuda && cuda > most) {
                most = cuda;
                best = name;
            }
        }
        if (!best.empty()) {
            const std::string wanted = best.substr(best.find("-cuda-"));
            for (const std::string& name : names) {
                if (starts(name, "cudart-") && ends(name, wanted)) {
                    return {best, name};
                }
            }
        }
    }
    if (machine.amd) {
        for (const std::string& name : names) {
            if (starts(name, "llama-") && name.find(system + "-rocm-") != std::string::npos && ends(name, tail)) {
                return {name};
            }
        }
    }
    if (machine.intel && machine.nvidia.empty()) {
        for (const char* kind : {"-sycl-fp16", "-sycl"}) {
            if (const std::string name = build(kind); !name.empty()) {
                return {name};
            }
        }
    }
    for (const char* kind : {"-vulkan", "", "-cpu"}) {
        if (const std::string name = build(kind); !name.empty()) {
            return {name};
        }
    }
    return {};
}

Names pick_koboldcpp(const Machine& machine, const Names& names) {
    if (machine.macos()) {
        return machine.arm64() ? first_of(names, {"koboldcpp-mac-arm64"}) : Names{};
    }
    if (!machine.x64()) {
        return {};
    }
    const bool cuda = machine.cuda >= 120;
    if (machine.windows()) {
        return first_of(names, cuda ? Names{"koboldcpp.exe"} : Names{"koboldcpp-nocuda.exe"});
    }
    return first_of(names, cuda ? Names{"koboldcpp-linux-x64"} : Names{"koboldcpp-linux-x64-nocuda"});
}

/// "llamafile-0.10.7", and neither the zip nor the one without its graphics
/// libraries beside it.
Names pick_llamafile(const Machine&, const Names& names) {
    for (const std::string& name : names) {
        if (starts(name, "llamafile-") && !ends(name, ".zip") && name.find("thin") == std::string::npos) {
            return {name};
        }
    }
    return {};
}

Names pick_ollama(const Machine& machine, const Names& names) {
    if (machine.macos()) {
        return first_of(names, {"ollama-darwin.tgz"});
    }
    const std::string base = std::string("ollama-") + (machine.windows() ? "windows-" : "linux-")
                           + (machine.arm64() ? "arm64" : "amd64");
    const std::string end  = machine.windows() ? ".zip" : ".tar.zst";
    Names             out  = first_of(names, {base + end});
    if (!out.empty() && machine.amd && machine.nvidia.empty()) {
        for (const std::string& more : first_of(names, {base + "-rocm" + end})) {
            out.push_back(more);
        }
    }
    return out;
}

/// "mistralrs-cuda132-sm120-x86_64-unknown-linux-gnu.tar.gz": built for one
/// CUDA and one generation of cards. A build runs on its own generation and,
/// compiled there on first use, on the ones after it, so the machine's oldest
/// card says which. The ones for data centers (90, 100) run on nothing else.
Names pick_mistralrs(const Machine& machine, const Names& names) {
    if (machine.macos()) {
        return machine.arm64() ? first_of(names, {"mistralrs-metal-aarch64-apple-darwin.tar.gz"}) : Names{};
    }
    if (machine.linux() && machine.cuda > 0) {
        const std::string tail = "-" + triple(machine) + ".tar.gz";
        std::string       best;
        int               best_cuda = 0;
        int               best_card = 0;
        for (const std::string& name : names) {
            int cuda = 0;
            int card = 0;
            if (!ends(name, tail) || std::sscanf(name.c_str(), "mistralrs-cuda%d-sm%d-", &cuda, &card) != 2) {
                continue;
            }
            const int least = machine.least_capability();
            if (cuda > machine.cuda || card > least || (card != least && (card == 90 || card == 100))) {
                continue;
            }
            if (card > best_card || (card == best_card && cuda > best_cuda)) {
                best      = name;
                best_cuda = cuda;
                best_card = card;
            }
        }
        if (!best.empty()) {
            return {best};
        }
    }
    return first_of(names, {"mistralrs-cpu-" + triple(machine) + (machine.windows() ? ".zip" : ".tar.gz")});
}

// --- the cards each can use -----------------------------------------------------

/// What Python runs on a card is made for NVIDIA's, and on a Mac for its own.
bool nvidia_alone(const Machine& machine, const Card& card) { return machine.macos() || !card.uuid.empty(); }

/// Every other maker's card leaves it to the processor.
bool intel_alone(const Machine&, const Card& card) {
    return card.uuid.empty() && format::to_lower(card.name).find("intel") != std::string::npos;
}

/// For Windows there is its build for the processor and no other.
bool mistralrs_uses(const Machine& machine, const Card& card) {
    return !machine.windows() && nvidia_alone(machine, card);
}

/// It builds its kernels for the first card the driver lists, whichever it is
/// told to run on, and another generation has none it can run then.
bool max_uses(const Machine& machine, const Card& card) {
    return std::any_of(machine.nvidia.begin(), machine.nvidia.end(), [&](const NvidiaCard& one) {
        return !card.uuid.empty() && one.uuid == card.uuid && one.capability == machine.first_capability;
    });
}

/// The build for NVIDIA's cards knows no others, and a machine with one gets
/// that build.
bool llama_server_uses(const Machine& machine, const Card& card) { return machine.cuda == 0 || nvidia_alone(machine, card); }

// --- what is left to do once the files are out ---------------------------------

/// KoboldCpp is one file that unpacks itself into a temporary folder at every
/// start, a gigabyte each time. It can do that once and for all, and is then
/// started from where it is.
bool settle_koboldcpp(const fs::path& folder, const std::function<bool()>& cancel, std::string& error) {
    std::error_code ec;
    fs::path        packed;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        if (starts(it->path().filename().string(), "koboldcpp")) {
            packed = it->path();
        }
    }
    if (packed.empty()) {
        error = "the download holds no KoboldCpp";
        return false;
    }
    const fs::path  out = folder / "app";
    const util::Ran ran = util::run({packed.string(), "--unpack", out.string()}, folder, {}, 900, cancel);
    if (ran.stopped) {
        error = "stopped";
        return false;
    }
    if (!ran.started || ran.status != 0 || !fs::is_directory(out, ec)) {
        error = "KoboldCpp would not unpack" + (ran.error.empty() ? std::string() : ": " + ran.error);
        return false;
    }
    fs::remove(packed, ec);
    return true;
}

/// llama.cpp's CUDA build comes in two archives, and the second, NVIDIA's own
/// libraries, unpacks into a folder of its own on Linux, where nothing looks
/// for them: they belong beside the program.
bool settle_llama_server(const fs::path& folder, const std::function<bool()>&, std::string& error) {
    std::error_code       ec;
    fs::path              program;
    std::vector<fs::path> apart;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code   none;
        const std::string name = it->path().filename().string();
        if (it->is_directory(none) && starts(name, "cudart-")) {
            apart.push_back(it->path());
        } else if (it->is_directory(none) && starts(name, "llama-")) {
            program = it->path();
        }
    }
    for (const fs::path& from : apart) {
        for (fs::directory_iterator it(from, ec), end; !program.empty() && !ec && it != end; it.increment(ec)) {
            fs::rename(it->path(), program / it->path().filename(), ec);
        }
        if (!ec && !program.empty()) {
            fs::remove(from, ec);
        }
    }
    if (ec) {
        error = "NVIDIA's libraries could not be put beside the program: " + ec.message();
        return false;
    }
    return true;
}

// --- how each is started ------------------------------------------------------

/// The cards a program is to see: NVIDIA's by the names their driver gives
/// them, and of others all there are, which is nearly always one. A program
/// shown one card calls it its first, whichever it is.
void show_cards(const Launch& launch, Command& out) {
    std::string nvidia;
    for (const Card& card : launch.cards) {
        if (!card.uuid.empty()) {
            nvidia += (nvidia.empty() ? "" : ",") + card.uuid;
        }
    }
    out.env.push_back("CUDA_VISIBLE_DEVICES=" + nvidia);
    if (launch.cards.empty()) {
        // The processor alone, for the ones that look for cards themselves.
        out.env.insert(out.env.end(), {"GGML_VK_VISIBLE_DEVICES=", "HIP_VISIBLE_DEVICES=", "ROCR_VISIBLE_DEVICES="});
    }
}

bool on_nvidia(const Launch& launch) { return !launch.cards.empty() && !launch.cards.front().uuid.empty(); }

/// The model under a name of its own in the runtime's working folder, for one
/// that looks around the model's folder or wants it in a place of its own. A
/// link, so nothing is copied.
bool link_model(const fs::path& model, const fs::path& at, std::string& error) {
    std::error_code ec;
    fs::create_directories(at.parent_path(), ec);
    fs::remove(at, ec);
    fs::create_symlink(model, at, ec);
    if (ec) {
        // Windows gives links to administrators only, and a second name for a
        // file on the same disk to everybody.
        ec.clear();
        fs::create_hard_link(model, at, ec);
    }
    if (ec) {
        error = "the model could not be linked into " + at.parent_path().string() + ": " + ec.message();
        return false;
    }
    return true;
}

bool write_file(const fs::path& file, std::string_view text, std::string& error) {
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    out.close();
    if (!out) {
        error = file.string() + " could not be written";
        return false;
    }
    return true;
}

/// mlx-lm's own server, in Crucible's training environment on a Mac.
bool command_mlx(const Launch& launch, Command& out, std::string&) {
    // "default_model" in every request is the model it was started with; the
    // path is the one place the model is named.
    out.argv = {launch.program.string(), "-m", "mlx_lm.server", "--model", launch.model.string(),
                "--host", "127.0.0.1", "--port", std::to_string(launch.port)};
    return true;
}

bool command_smallm(const Launch& launch, Command& out, std::string&) {
    // A prompt that does not fit is refused, and Crucible lets go of the
    // oldest of the conversation. Left to itself it drops the middle, from
    // three quarters of the context on, and says nothing.
    out.argv = {launch.program.string(), "serve", launch.model.string(), "--host", "127.0.0.1",
                "--port", std::to_string(launch.port), "--ctx", std::to_string(launch.context), "--parallel", "1",
                "--overflow", "stop"};
    out.ready = "/health";
    if (launch.cards.empty()) {
        out.argv.insert(out.argv.end(), {"--device", "cpu"});
        return true;
    }
    // It has numbers of its own for the cards, which it prints.
    const util::Ran   ran     = util::run({launch.program.string(), "devices"}, {}, {}, 30);
    const std::string numbers = detail::smallm_devices(ran.output, launch.cards);
    out.argv.insert(out.argv.end(), {"--device", numbers.empty() ? std::string("auto") : numbers});
    return true;
}

bool command_llama_server(const Launch& launch, Command& out, std::string&) {
    out.argv = {launch.program.string(), "--model", launch.model.string(), "--host", "127.0.0.1",
                "--port", std::to_string(launch.port), "--ctx-size", std::to_string(launch.context),
                "--parallel", "1", "--jinja", "--no-webui"};
    out.ready = "/health";
    if (launch.cards.empty()) {
        out.argv.insert(out.argv.end(), {"--device", "none", "--n-gpu-layers", "0"});
    }
    show_cards(launch, out);
    return true;
}

bool command_koboldcpp(const Launch& launch, Command& out, std::string&) {
    out.argv = {launch.program.string(), "--model", launch.model.string(), "--host", "127.0.0.1",
                "--port", std::to_string(launch.port), "--contextsize", std::to_string(launch.context),
                "--skiplauncher", "--quiet", "--jinja"};
    if (launch.cards.empty()) {
        out.argv.push_back("--usecpu");
    } else if (on_nvidia(launch)) {
        // All it is shown. Told a number it shows itself that card of the
        // machine's, whichever it had been given.
        out.argv.insert(out.argv.end(), {"--usecuda", "all"});
    } else {
        out.argv.push_back("--usevulkan");
    }
    out.lines = detail::lines_on_koboldcpp(chat_template(launch.model));
    show_cards(launch, out);
    return true;
}

bool command_llamafile(const Launch& launch, Command& out, std::string&) {
#if !defined(_WIN32)
    // One file for every system: to this one it is a shell script that
    // starts the rest of itself.
    out.argv = {"sh"};
#endif
    out.argv.insert(out.argv.end(),
                    {launch.program.string(), "--server", "--model", launch.model.string(), "--host", "127.0.0.1",
                     "--port", std::to_string(launch.port), "-c", std::to_string(launch.context), "--jinja"});
    out.ready = "/health";
    if (launch.cards.empty()) {
        out.argv.insert(out.argv.end(), {"--gpu", "disable"});
    }
    show_cards(launch, out);
    return true;
}

bool command_ollama(const Launch& launch, Command& out, std::string&) {
    // Its models live in a store of its own, where a model is named by what
    // is in it. The file is linked in under that name rather than copied,
    // and Ollama told of it once it listens.
    const fs::path store = launch.folder.parent_path() / "store";
    out.argv             = {launch.program.string(), "serve"};
    out.model            = "crucible";
    out.ready            = "/api/version";
    out.env              = {"OLLAMA_HOST=127.0.0.1:" + std::to_string(launch.port),
                            "OLLAMA_MODELS=" + store.string(),
                            "OLLAMA_CONTEXT_LENGTH=" + std::to_string(launch.context),
                            "OLLAMA_KEEP_ALIVE=-1",
                            "OLLAMA_NUM_PARALLEL=1",
                            "OLLAMA_MAX_LOADED_MODELS=1",
                            "OLLAMA_NO_CLOUD=1",
                            "OLLAMA_NOPRUNE=1"};
    out.once_up = [store, model = launch.model, name = out.model](const std::string& base,
                                                                  const std::function<bool()>& cancel,
                                                                  std::string& error) {
        return ollama::tell_of(base, store, model, name, cancel, error);
    };
    show_cards(launch, out);
    return true;
}

bool command_mistralrs(const Launch& launch, Command& out, std::string& error) {
    out.argv = {launch.program.string(), "serve", "--host", "127.0.0.1", "--port", std::to_string(launch.port),
                "--no-ui", "--token-source", "none", "--max-seqs", "1",
                // Its own choice is nearly the whole card, and what is left is
                // then too little to work in.
                "--kv-cache", std::to_string(launch.context) + "tokens"};
    if (launch.format == Format::Gguf) {
        // It looks for a projector beside the model, and gives up over a
        // folder with several: a folder with the one model in it.
        const fs::path alone = launch.work / launch.model.filename();
        if (!link_model(launch.model, alone, error)) {
            return false;
        }
        out.argv.insert(out.argv.end(), {"--max-model-len", std::to_string(launch.context), "--format", "gguf",
                                         "-m", launch.work.string(), "-f", launch.model.filename().string()});
    } else {
        out.argv.insert(out.argv.end(), {"-m", launch.model.string()});
    }
    // The builds for cards bring CUDA's libraries. The one for the processor
    // is what a machine gets that none of them is for.
    std::error_code ec;
    if (launch.cards.empty() || (!machine_here().macos() && !fs::exists(launch.program.parent_path() / "lib", ec))) {
        out.argv.push_back("--cpu");
        // Without the cache made for cards, which the processor has none of.
        const auto cache = std::find(out.argv.begin(), out.argv.end(), "--kv-cache");
        out.argv.erase(cache, cache + 2);
    }
    out.model = "default";
    show_cards(launch, out);
#if defined(__linux__)
    out.env.push_back("LD_LIBRARY_PATH=" + (launch.program.parent_path() / "lib").string());
#endif
    return true;
}

/// Its environment's folder of programs first on PATH: some of these start
/// tools they installed by name.
void in_environment(const Launch& launch, Command& out) {
    const char* path = std::getenv("PATH");
#if defined(_WIN32)
    const char separator = ';';
#else
    const char separator = ':';
#endif
    out.env.push_back("PATH=" + launch.program.parent_path().string()
                      + (path != nullptr ? separator + std::string(path) : std::string()));
}

/// Where sockets go: a path of more than about a hundred letters cannot name
/// one, and the runtime's own folder is well past that.
std::string short_folder() {
    std::error_code ec;
    const fs::path  folder = fs::temp_directory_path(ec);
    return ec ? std::string("/tmp") : folder.string();
}

std::string figure(double value) {
    std::ostringstream out;
    out.precision(3);
    out << std::fixed << value;
    return out.str();
}

bool command_vllm(const Launch& launch, Command& out, std::string&) {
    out.argv = {launch.program.string(), "-m", "vllm.entrypoints.cli.main", "serve", launch.model.string(),
                "--served-model-name", out.model, "--host", "127.0.0.1", "--port", std::to_string(launch.port),
                "--max-model-len", std::to_string(launch.context), "--max-num-seqs", "1",
                "--gpu-memory-utilization", figure(detail::share_of_card(launch))};
    const std::string_view reader = detail::call_reader(chat_template(launch.model)).vllm;
    out.tools                     = launch.tools && !reader.empty();
    if (out.tools) {
        out.argv.insert(out.argv.end(), {"--enable-auto-tool-choice", "--tool-call-parser", std::string(reader)});
    }
    out.env = {"VLLM_NO_USAGE_STATS=1", "VLLM_RPC_BASE_PATH=" + short_folder()};
    in_environment(launch, out);
    show_cards(launch, out);
    return true;
}

bool command_sglang(const Launch& launch, Command& out, std::string&) {
    out.argv = {launch.program.string(), "-m", "sglang.launch_server", "--model-path", launch.model.string(),
                "--served-model-name", out.model, "--host", "127.0.0.1", "--port", std::to_string(launch.port),
                "--context-length", std::to_string(launch.context), "--max-running-requests", "1",
                "--mem-fraction-static", figure(detail::share_of_card(launch)), "--log-level", "warning",
                // Its other choices want NVIDIA's whole toolkit installed.
                "--attention-backend", "triton", "--sampling-backend", "pytorch",
                // A minute at every start, and four for a quantized model, to
                // read long prompts of many people at once a little faster.
                "--disable-prefill-cuda-graph"};
    out.tools = launch.tools;
    if (out.tools) {
        out.argv.insert(out.argv.end(), {"--tool-call-parser", std::string(detail::call_reader(chat_template(launch.model)).sglang)});
    }
    // So does a kernel for DeepSeek's largest, to be so much as looked at.
    out.env = {"SGLANG_ENABLE_JIT_DEEPGEMM=0"};
    if (const std::string gxx = machine_here().gxx; !gxx.empty()) {
        out.env.insert(out.env.end(), {"CXX=" + gxx, "NVCC_CCBIN=" + gxx});
    }
    in_environment(launch, out);
    show_cards(launch, out);
    return true;
}

bool command_lmdeploy(const Launch& launch, Command& out, std::string&) {
    out.argv = {launch.program.string(), "-m", "lmdeploy", "serve", "api_server", launch.model.string(),
                "--model-name", out.model, "--server-name", "127.0.0.1", "--server-port", std::to_string(launch.port),
                "--backend", "pytorch", "--session-len", std::to_string(launch.context), "--max-batch-size", "1",
                "--cache-max-entry-count", figure(detail::share_of_rest(launch))};
    const std::string_view reader = detail::call_reader(chat_template(launch.model)).lmdeploy;
    out.tools                     = launch.tools && !reader.empty();
    if (out.tools) {
        out.argv.insert(out.argv.end(), {"--tool-call-parser", std::string(reader)});
    }
    in_environment(launch, out);
    show_cards(launch, out);
    return true;
}

/// A script the environment has as a program: "transformers". On Windows it
/// is one, and elsewhere the environment's Python is handed it.
std::vector<std::string> installed_script(const Launch& launch, const std::string& name) {
    const fs::path script = launch.program.parent_path() / name;
#if defined(_WIN32)
    return {script.string() + ".exe"};
#else
    return {launch.program.string(), script.string()};
#endif
}

/// The part of a model folder's config.json that is about words. One that also
/// sees or hears keeps the figures of that apart. An empty object without one.
json text_config(const fs::path& folder) {
    std::ifstream in(folder / "config.json", std::ios::binary);
    json          config = in ? json::parse(in, nullptr, /*allow_exceptions=*/false) : json();
    if (!config.is_object()) {
        return json::object();
    }
    const auto text = config.find("text_config");
    return text != config.end() && text->is_object() ? json(*text) : config;
}

std::uint64_t count_in(const json& config, const char* key) {
    const auto found = config.find(key);
    return found != config.end() && found->is_number_unsigned() ? found->get<std::uint64_t>() : 0;
}

/// How many tokens MAX is to read in a step. It writes out every score of one,
/// four bytes for each head, token of the step and token of the context. Its
/// own 8192 at a time would be 32 GB for a long chat with a middling model, and
/// 512 read nearly as fast.
int max_step(const Launch& launch) {
    const std::uint64_t each = 4 * std::max<std::uint64_t>(count_in(text_config(launch.model), "num_attention_heads"), 1)
                             * static_cast<std::uint64_t>(std::max(launch.context, 0));
    int step = 512;
    while (step > 128 && each * static_cast<std::uint64_t>(step) > (std::uint64_t{512} << 20)) {
        step /= 2;
    }
    return step;
}

/// The share of a card MAX is told. It counts from nineteen twentieths of what
/// is free as it starts, takes off the weights and six gigabytes for its steps,
/// which with these it never fills, and gives the context what is left. So this
/// may be more than one.
double max_share(const Launch& launch) {
    if (launch.cards.empty() || launch.cards.front().total == 0) {
        return 0.9;
    }
    const Card&  card    = launch.cards.front();
    const double all     = 0.95 * static_cast<double>(card.free > 0 ? card.free : card.total);
    const double weights = static_cast<double>(model_bytes(launch.model));
    const double context = static_cast<double>(detail::context_bytes_per_token(launch.model)) * launch.context;
    // A tenth over the context, which it deals out in blocks, and half a
    // gigabyte, since what is free changes until it has started.
    return (weights + (context > 0 ? context * 1.1 : 2.0e9) + 5.0e8 + 6.0 * (1ULL << 30)) / all;
}

bool command_max(const Launch& launch, Command& out, std::string&) {
    out.argv = installed_script(launch, "max");
    out.argv.insert(out.argv.end(), {"serve", "--model", launch.model.string(), "--served-model-name", out.model,
                                     "--host", "127.0.0.1", "--port", std::to_string(launch.port),
                                     "--max-length", std::to_string(launch.context), "--max-batch-size", "1",
                                     "--max-batch-input-tokens", std::to_string(max_step(launch)),
                                     "--device-memory-utilization", figure(max_share(launch)),
                                     // For pictures, which it is never sent from here.
                                     "--vision-cache-utilization", "0",
                                     // It took all that was left of the card for Qwen3.5, and made nothing faster.
                                     "--no-device-graph-capture",
                                     // It leaves the penalties of a request out without this.
                                     "--enable-penalties",
                                     // Its other engine keeps six gigabytes free for every model.
                                     "--legacy",
                                     // NVIDIA's library for multiplying matrices is not in its packages.
                                     "--disable-vendor-blas-fallback"});
    // It reports each start to its maker otherwise. What it builds for the card
    // is as large as a small model, and of no use to its next version. Left to
    // measure its steps, it tries one with the largest picture there is, which
    // wants more than most cards have.
    out.env = {"MAX_SERVE_DISABLE_TELEMETRY=1", "MODULAR_TELEMETRY_ENABLED=0", "MODULAR_CRASH_REPORTING_ENABLED=0",
               "OTEL_SDK_DISABLED=true", "MODULAR_CACHE_DIR=" + (launch.folder / "kept").string(),
               "MAX_MEMORY_MEASURE_DISABLE=1"};
    in_environment(launch, out);
    show_cards(launch, out);
    return true;
}

bool command_transformers(const Launch& launch, Command& out, std::string&) {
    out.argv = installed_script(launch, "transformers");
    out.argv.insert(out.argv.end(), {"serve", launch.model.string(), "--host", "127.0.0.1", "--port",
                                     std::to_string(launch.port), "--max-model-len", std::to_string(launch.context),
                                     "--device", launch.cards.empty() ? "cpu" : "auto"});
    out.model = launch.model.string();
    // Kernels it would fetch from the hub as the model loads.
    out.env = {"USE_HUB_KERNELS=NO"};
    in_environment(launch, out);
    show_cards(launch, out);
    return true;
}

#if defined(__linux__)
/// Which card Vulkan's loader is to show, by the number of its kind, which
/// Linux has under where it sits: "0x2786". Empty where that is not said.
std::string kind_of_card(const Card& card) {
    // NVIDIA's driver writes eight digits before the first colon, Linux four.
    const std::string at = format::to_lower(card.pci.size() > 12 ? card.pci.substr(card.pci.size() - 12) : card.pci);
    std::ifstream     in("/sys/bus/pci/devices/" + at + "/device");
    std::string       kind;
    in >> kind;
    return kind;
}
#endif

/// Everything in `folder` but the `most` that were used last.
void keep_last(const fs::path& folder, std::size_t most) {
    std::vector<std::pair<fs::file_time_type, fs::path>> all;
    std::error_code                                      ec;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code none;
        all.emplace_back(fs::last_write_time(it->path(), none), it->path());
    }
    std::sort(all.begin(), all.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    for (std::size_t i = most; i < all.size(); ++i) {
        fs::remove_all(all[i].second, ec);
    }
}

bool command_litert(const Launch& launch, Command& out, std::string& error) {
    // It keeps what it makes of a model for the card beside the file it is
    // given, and loads in half the time from that. It is as large as the
    // model, so the file is linked into a folder of the runtime's own, and
    // what is there of all but the last two models goes.
    const fs::path store = launch.folder / "kept";
    std::string    name  = launch.model.stem().string();
    for (char& c : name) {
        const bool plain = std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '.' || c == '-' || c == '_';
        c                = plain ? c : '_';   // a request's name for a model ends at a comma
    }
    name += "-" + std::to_string(model_bytes(launch.model));
    const fs::path own = store / "models" / name;
    if (!link_model(launch.model, own / "model.litertlm", error)) {
        return false;
    }
    std::error_code ec;
    fs::last_write_time(own, fs::file_time_type::clock::now(), ec);   // used now, whether or not anything in it is new
    keep_last(store / "models", 2);

    json how{{"backend", launch.cards.empty() ? "cpu" : "gpu"}, {"max_num_tokens", launch.context}, {"cache", "disk"}};
    // On a card it works in half precision, and the smallest models forget
    // what they know: the capital of France is Lille there, and Paris in full.
    // That is as fast on NVIDIA's, and takes more of the card.
    if (on_nvidia(launch) && launch.cards.front().free > 3 * model_bytes(launch.model) + (std::uint64_t{2} << 30)) {
        how["activation_data_type"] = "fp32";
    }
    const fs::path file = launch.work / "config.json";
    if (!write_file(file, json{{"default", how}}.dump(2) + "\n", error)) {
        return false;
    }
    out.argv = installed_script(launch, "litert-lm");
    out.argv.insert(out.argv.end(), {"serve", "--config", file.string(), "--host", "127.0.0.1", "--port",
                                     std::to_string(launch.port)});
    out.model = name;
    out.env   = {"LITERT_LM_DIR=" + store.string()};
#if defined(__linux__)
    // It takes the first card Vulkan has, so it is shown the one.
    if (const std::string kind = launch.cards.empty() ? std::string() : kind_of_card(launch.cards.front()); !kind.empty()) {
        out.env.push_back("VK_LOADER_DEVICE_ID_FILTER=" + kind);
    }
#endif
    show_cards(launch, out);
    return true;
}

bool command_openvino(const Launch& launch, Command& out, std::string& error) {
    const fs::path script = launch.work / "serve.py";
    if (!write_file(script, {reinterpret_cast<const char*>(embedded::kOpenVinoServePy), embedded::kOpenVinoServePy_size},
                    error)) {
        return false;
    }
    // -I: nothing of the user's own Python, and nothing beside the script.
    out.argv = {launch.program.string(), "-I", "-u", script.string(), "--model", launch.model.string(),
                "--port", std::to_string(launch.port), "--context", std::to_string(launch.context)};
    if (!launch.cards.empty()) {
        out.argv.insert(out.argv.end(), {"--card", launch.cards.front().name,
                                         "--cache", (launch.folder / "kept").string()});
    }
    show_cards(launch, out);
    return true;
}

bool command_exllamav3(const Launch& launch, Command& out, std::string& error) {
    // TabbyAPI is told everything in a file.
    const json config{
        {"network", {{"host", "127.0.0.1"}, {"port", launch.port}, {"disable_auth", true},
                     {"allowed_origins", json::array()}, {"disable_fetch_requests", true}, {"web_ui", false}}},
        {"model", {{"model_dir", launch.model.parent_path().string()}, {"model_name", launch.model.filename().string()},
                   {"max_seq_len", launch.context}, {"cache_size", launch.context}}}};
    const fs::path file = launch.work / "config.yml";
    if (!write_file(file, config.dump(2) + "\n", error)) {   // JSON is YAML
        return false;
    }
    out.argv  = {launch.program.string(), (launch.folder / "app" / "main.py").string(), "--config", file.string()};
    out.model = launch.model.filename().string();
    in_environment(launch, out);
    show_cards(launch, out);
    return true;
}

// --- the packages of the Python ones -------------------------------------------

Packages packages_vllm(const Machine&) { return {"vllm", {}, "3.12", {}, false, {}}; }
Packages packages_sglang(const Machine&) { return {"sglang", {}, "3.12", {}, false, {}}; }
Packages packages_lmdeploy(const Machine&) { return {"lmdeploy", {}, "3.12", {}, false, {}}; }

/// Qwen 3's text models are in the second of its parts.
Packages packages_max(const Machine&) { return {"max", "serve,contrib", "3.12", {}, false, {}}; }

Packages packages_litert(const Machine&) { return {"litert-lm", {}, "3.12", {}, false, {}}; }
Packages packages_openvino(const Machine&) { return {"openvino-genai", {}, "3.12", {}, false, {}}; }

Packages packages_transformers(const Machine&) {
    // The last two are for models whose weights were rounded off with them.
    return {"transformers", "serving", "3.12", {"torch", "accelerate", "bitsandbytes", "compressed-tensors"}, true, {}};
}

Packages packages_exllamav3(const Machine& machine) {
    return {"exllamav3", machine.cuda >= 130 ? "cu13" : "cu12", "3.12", {}, false, "theroyallab/tabbyAPI"};
}

std::string needs_exllamav3(const Machine& machine) {
    if (machine.macos() || !machine.x64()) {
        return "Linux and Windows only";
    }
    if (machine.nvidia.empty()) {
        return "Needs an NVIDIA card";
    }
    // What it compiles with on Windows is in its download.
    return machine.linux() && !machine.cc ? "Needs gcc or clang" : std::string();
}

std::string needs_mac(const Machine& machine) {
    return machine.macos() && machine.arm64() ? std::string() : "Apple silicon only";
}

std::vector<Runner> make_catalog() {
    std::vector<Runner> all;
    const auto add = [&all]() -> Runner& { return all.emplace_back(); };
    {
        Runner& r = add();
        r.id = kLlama, r.name = "llama.cpp", r.about = "Built in", r.terms = "MIT";
        r.page  = "https://github.com/ggml-org/llama.cpp";
        r.reads = {Format::Gguf}, r.source = Source::BuiltIn, r.needs = runs_anywhere;
    }
    {
        Runner& r = add();
        r.id = "mlx", r.name = "MLX", r.about = "Apple's own", r.terms = "MIT";
        r.page  = "https://github.com/ml-explore/mlx-lm";
        r.reads = {Format::Mlx, Format::Safetensors}, r.source = Source::Trainer, r.needs = needs_mac;
        r.command = command_mlx, r.wants_limit = true;
    }
    {
        Runner& r = add();
        r.id = "smallm", r.name = "SmaLLM", r.about = "Small models, any card or processor", r.terms = "MIT";
        r.page       = "https://github.com/mattsaund/SmaLLM";
        r.reads      = {Format::Gguf}, r.needs = runs_anywhere;
        r.repository = "mattsaund/SmaLLM", r.pick = pick_smallm, r.program = "smallm", r.command = command_smallm;
        r.divides    = true;
    }
    {
        Runner& r = add();
        r.id = "llama-server", r.name = "llama-server", r.about = "llama.cpp's own server, always the newest";
        r.page  = "https://github.com/ggml-org/llama.cpp/tree/master/tools/server", r.terms = "MIT";
        r.reads = {Format::Gguf}, r.needs = runs_anywhere;
        r.repository = "ggml-org/llama.cpp", r.points_to = "nightly-tag.txt";
        r.pick = pick_llama_server, r.program = "llama-server", r.command = command_llama_server;
        r.settle = settle_llama_server, r.uses = llama_server_uses;
        r.divides = true;
    }
    {
        Runner& r = add();
        r.id = "koboldcpp", r.name = "KoboldCpp", r.about = "llama.cpp for long chats and stories";
        r.page  = "https://github.com/LostRuins/koboldcpp", r.terms = "AGPL-3.0";
        r.reads = {Format::Gguf};
        r.needs = [](const Machine& m) {
            return m.windows() || m.macos() == m.arm64() ? std::string() : std::string("No build for this machine");
        };
        r.repository = "LostRuins/koboldcpp", r.pick = pick_koboldcpp, r.program = "koboldcpp-launcher";
        r.settle = settle_koboldcpp, r.command = command_koboldcpp, r.wants_limit = true, r.divides = true;
        r.counts = "/api/extra/tokencount";
        r.slow_first = true;
    }
    {
        Runner& r = add();
        r.id = "llamafile", r.name = "llamafile", r.about = "llama.cpp in one file, from Mozilla", r.terms = "Apache-2.0";
        r.page  = "https://github.com/mozilla-ai/llamafile";
        r.reads = {Format::Gguf}, r.needs = needs_llamafile;
        r.repository = "mozilla-ai/llamafile", r.pick = pick_llamafile, r.program = "llamafile";
        r.command = command_llamafile, r.divides = true, r.slow_first = true;
    }
    {
        Runner& r = add();
        r.id = "ollama", r.name = "Ollama", r.about = "llama.cpp the way Ollama runs it", r.terms = "MIT";
        r.page  = "https://github.com/ollama/ollama";
        r.reads = {Format::Gguf}, r.needs = runs_anywhere;
        r.repository = "ollama/ollama", r.pick = pick_ollama, r.program = "ollama";
        r.command = command_ollama, r.off_is_none = true, r.divides = true, r.slow_first = true;
    }
    {
        Runner& r = add();
        r.id = "mistralrs", r.name = "mistral.rs", r.about = "GGUF and Hugging Face models, in Rust", r.terms = "MIT";
        r.page  = "https://github.com/EricLBuehler/mistral.rs";
        r.reads = {Format::Gguf, Format::Safetensors}, r.needs = runs_anywhere;
        r.repository = "EricLBuehler/mistral.rs", r.pick = pick_mistralrs, r.program = "mistralrs";
        r.command = command_mistralrs, r.divides = true, r.slow_first = true, r.uses = mistralrs_uses;
        r.refuses = {"awq", "gptq"};   // it loads them, and answers in nonsense
    }
    {
        Runner& r = add();
        r.id = "transformers", r.name = "Transformers", r.about = "Runs nearly every model, slowly";
        r.page  = "https://github.com/huggingface/transformers", r.terms = "Apache-2.0";
        r.reads = {Format::Safetensors}, r.source = Source::Packages, r.needs = needs_torch;
        r.packages = packages_transformers, r.command = command_transformers, r.wants_limit = true;
        r.divides = true, r.plain_sampling = true, r.uses = nvidia_alone, r.download = 3'250'000'000ULL;
        // The first two in a package that is only to be had as source, for a
        // compiler, and the last with code it would fetch from the hub.
        r.refuses = {"awq", "gptq", "fp8"};
    }
    {
        Runner& r = add();
        r.id = "vllm", r.name = "vLLM", r.about = "What most servers run, fast once it is up", r.terms = "Apache-2.0";
        r.page  = "https://github.com/vllm-project/vllm";
        r.reads = {Format::Safetensors}, r.source = Source::Packages, r.needs = linux_with_cuda_and_cc;
        r.packages = packages_vllm, r.command = command_vllm, r.card_only = true, r.uses = nvidia_alone;
        r.download = 4'160'000'000ULL;
        r.slow_first = true;
        r.refuses    = {"bitsandbytes"};
    }
    {
        Runner& r = add();
        r.id = "sglang", r.name = "SGLang", r.about = "Like vLLM, fast once it is up", r.terms = "Apache-2.0";
        r.page  = "https://github.com/sgl-project/sglang";
        r.reads = {Format::Safetensors}, r.source = Source::Packages, r.needs = needs_sglang;
        r.packages = packages_sglang, r.command = command_sglang, r.card_only = true, r.uses = nvidia_alone;
        r.download = 4'120'000'000ULL;
        r.slow_first = true;
        r.refuses    = {"bitsandbytes"};   // with the package beside it too
    }
    {
        Runner& r = add();
        r.id = "lmdeploy", r.name = "LMDeploy", r.about = "Like vLLM, up sooner", r.terms = "Apache-2.0";
        r.page  = "https://github.com/InternLM/lmdeploy";
        r.reads = {Format::Safetensors}, r.source = Source::Packages, r.needs = linux_with_cuda_and_cc;
        r.packages = packages_lmdeploy, r.command = command_lmdeploy, r.card_only = true, r.uses = nvidia_alone;
        r.download = 4'270'000'000ULL;
        r.refuses  = {"gptq", "bitsandbytes", "compressed-tensors"};
    }
    {
        Runner& r = add();
        r.id = "max", r.name = "MAX", r.about = "Small and quick to load, not open source";
        r.page  = "https://github.com/modular/modular", r.terms = "Modular's MAX license";
        r.reads = {Format::Safetensors}, r.source = Source::Packages, r.needs = needs_max;
        r.packages = packages_max, r.command = command_max, r.card_only = true, r.uses = max_uses;
        r.slow_first = true, r.download = 310'000'000ULL;
        r.refuses  = {"awq", "gptq", "bitsandbytes", "compressed-tensors"};
    }
    {
        Runner& r = add();
        r.id = "exllamav3", r.name = "ExLlamaV3", r.about = "EXL3 models, through TabbyAPI", r.terms = "AGPL-3.0";
        r.page  = "https://github.com/theroyallab/tabbyAPI";
        r.reads = {Format::Exl3}, r.source = Source::Packages, r.needs = needs_exllamav3;
        r.packages = packages_exllamav3, r.command = command_exllamav3, r.card_only = true, r.uses = nvidia_alone;
        r.download = 3'300'000'000ULL;
    }
    {
        Runner& r = add();
        r.id = "litert", r.name = "LiteRT-LM", r.about = "Google's own, for Gemma and other small models";
        r.page  = "https://github.com/google-ai-edge/LiteRT-LM", r.terms = "Apache-2.0";
        r.reads = {Format::LiteRt}, r.source = Source::Packages, r.needs = needs_litert;
        r.packages = packages_litert, r.command = command_litert, r.off_is_none = true, r.slow_first = true;
        r.same_lots = true;
        r.download = 80'000'000ULL;
    }
    {
        Runner& r = add();
        r.id = "openvino", r.name = "OpenVINO", r.about = "Intel's own, for its cards and processors";
        r.page  = "https://github.com/openvinotoolkit/openvino.genai", r.terms = "Apache-2.0";
        r.reads = {Format::OpenVino}, r.source = Source::Packages, r.needs = needs_openvino;
        r.packages = packages_openvino, r.command = command_openvino, r.uses = intel_alone;
        r.download = 120'000'000ULL;
    }
    return all;
}

}  // namespace

bool Runner::reads_format(Format format) const {
    return std::find(reads.begin(), reads.end(), format) != reads.end();
}

std::vector<Card> usable(const Runner& runner, std::vector<Card> cards, const Machine& machine) {
    if (runner.uses != nullptr) {
        cards.erase(std::remove_if(cards.begin(), cards.end(),
                                   [&](const Card& card) { return !runner.uses(machine, card); }),
                    cards.end());
    }
    return cards;
}

std::string surprise_here(const Runner& runner, const Machine& machine) {
    std::vector<Card> cards;
    for (const NvidiaCard& one : machine.nvidia) {
        cards.push_back({one.name, one.uuid, one.pci, 0, 0});
    }
    if (cards.empty() && machine.amd) {
        cards.emplace_back();
    }
    const std::vector<Card> used = usable(runner, cards, machine);
    if (used.size() == cards.size() || (used.empty() && runner.card_only)) {
        return {};   // one that runs on nothing else says what it needs
    }
    std::vector<std::string> names;
    for (const Card& card : used) {
        const std::string name = starts(card.name, "NVIDIA ") ? card.name.substr(7) : card.name;
        if (std::find(names.begin(), names.end(), name) == names.end()) {
            names.push_back(name);
        }
    }
    std::string where;
    for (std::size_t i = 0; i < names.size(); ++i) {
        where += (i == 0 ? "" : i + 1 == names.size() ? " and " : ", ") + names[i];
    }
    return "on the " + (where.empty() ? std::string("processor") : where) + " here";
}

bool Runner::takes(std::string_view method) const {
    return std::find(refuses.begin(), refuses.end(), method) == refuses.end();
}

const std::vector<Runner>& catalog() {
    static const std::vector<Runner> all = make_catalog();
    return all;
}

const Runner* find(std::string_view id) {
    for (const Runner& one : catalog()) {
        if (one.id == id) {
            return &one;
        }
    }
    return id == uv().id ? &uv() : nullptr;
}

bool any_reads(Format format) {
    const std::vector<Runner>& all = catalog();
    return std::any_of(all.begin(), all.end(), [format](const Runner& one) { return one.reads_format(format); });
}

const Runner& uv() {
    static const Runner row = [] {
        Runner r;
        r.id = "uv", r.name = "uv", r.about = "Installs the Python ones", r.terms = "MIT OR Apache-2.0";
        r.page = "https://github.com/astral-sh/uv", r.needs = runs_anywhere;
        r.repository = "astral-sh/uv", r.pick = pick_uv, r.program = "uv";
        return r;
    }();
    return row;
}

namespace detail {

std::uint64_t context_bytes_per_token(const fs::path& folder) {
    const json          config = text_config(folder);
    const auto          number = [&config](const char* key) { return count_in(config, key); };
    const std::uint64_t layers = number("num_hidden_layers");
    const std::uint64_t heads  = number("num_attention_heads");
    const std::uint64_t kept   = number("num_key_value_heads") > 0 ? number("num_key_value_heads") : heads;
    const std::uint64_t width  = number("head_dim") > 0 ? number("head_dim") : heads > 0 ? number("hidden_size") / heads : 0;
    return 2 * layers * kept * width * 2;   // a key and a value, sixteen bits each
}

double share_of_card(const Launch& launch) {
    constexpr double kLeast = 0.05;
    constexpr double kMost  = 0.92;
    if (launch.cards.empty() || launch.cards.front().total == 0) {
        return 0.8;
    }
    const Card&  card    = launch.cards.front();
    const double weights = static_cast<double>(model_bytes(launch.model));
    const double context = static_cast<double>(context_bytes_per_token(launch.model)) * launch.context;
    // A tenth over the weights and the context, and two gigabytes to work in.
    const double wanted  = (weights + context) * 1.1 + 2.0e9;
    const double total   = static_cast<double>(card.total);
    const double free    = card.free > 0 ? static_cast<double>(card.free) / total - 0.03 : kMost;
    return std::clamp(wanted / total, kLeast, std::clamp(free, kLeast, kMost));
}

double share_of_rest(const Launch& launch) {
    if (launch.cards.empty() || launch.cards.front().total == 0) {
        return 0.8;
    }
    const Card&  card    = launch.cards.front();
    const double room    = static_cast<double>(card.free > 0 ? card.free : card.total);
    const double rest    = room - static_cast<double>(model_bytes(launch.model)) - 1.0e9;
    const double context = static_cast<double>(context_bytes_per_token(launch.model)) * launch.context;
    // A tenth over it, and half a gigabyte: it is dealt out in blocks.
    const double wanted = context * 1.1 + 5.0e8;
    return rest <= 0 ? 0.8 : std::clamp(wanted / rest, 0.03, 0.8);
}

CallReader call_reader(std::string_view chat_template) {
    struct Way {
        std::vector<std::string_view> marks;   ///< each of them in the template
        CallReader                    reader;
    };
    // The first that fits: what comes first here has the marks of what comes
    // later in it as well.
    static const std::vector<Way> ways{
        {{"<function="}, {"qwen3_coder", "qwen3coder"}},   // Qwen 3 Coder, and Qwen from 3.5 on
        {{"<arg_key>"}, {"glm47", "glm47"}},
        {{"<|tool_call>"}, {"gemma4", ""}},
        {{"<|tool_call_start|>"}, {"lfm2", ""}},
        {{"<minimax:tool_call>"}, {"minimax_m2", ""}},
        {{"<|tool_calls_section_begin|>"}, {"kimi_k2", "kimi_k2"}},
        {{"[TOOL_CALLS]"}, {"mistral", ""}},
        {{"<|channel|>", "functions."}, {"openai", ""}},   // gpt-oss
        {{"<tool_call>", "\"name\": ", "\"arguments\": "}, {"hermes", "qwen3", "qwen"}},
        {{"<|start_header_id|>", "\"parameters\": "}, {"llama3_json", "llama3", "llama3"}},
    };
    for (const Way& way : ways) {
        if (std::all_of(way.marks.begin(), way.marks.end(), [chat_template](std::string_view mark) {
                return chat_template.find(mark) != std::string_view::npos;
            })) {
            return way.reader;
        }
    }
    return {};
}

bool lines_on_koboldcpp(std::string_view chat_template) {
    // The mark, and what else has to be in the template for it to look for it.
    constexpr std::array<std::array<std::string_view, 2>, 14> kKnown{{
        {"<tool_call>", ""},
        {"<|tool_call>", ""},
        {"[TOOL_CALLS]", ""},
        {"<|tool_call_begin|>", ""},
        {"<｜tool▁call▁begin｜>", ""},
        {"<seed:tool_call>", ""},
        {"<minimax:tool_call>", ""},
        {"<ifm|tool_calls>", ""},
        {"<|content_invoke_tool_json|>", ""},
        {"<|tool_call_start|>", "CONTINUE_FINAL_MESSAGE_TAG"},
        {"<|START_ACTION|>", "<|START_OF_TURN_TOKEN|>"},
        {"<tool_calls>", "[BEGIN FINAL RESPONSE]"},
        {"<function name=\"", "<param name=\""},
        {"<atem:function_calls>", "<|eom|>"},
    }};
    const auto has = [chat_template](std::string_view mark) {
        return chat_template.find(mark) != std::string_view::npos;
    };
    // gpt-oss makes its calls the one way whatever it is told, and told the
    // lines it wrote one file in six.
    return !has("<|channel|>")
        && std::none_of(kKnown.begin(), kKnown.end(), [&has](const auto& one) { return has(one[0]) && has(one[1]); });
}

bool knows_no_reader(std::string_view error) {
    const std::string said = format::to_lower(error);
    return said.find("tool") != std::string::npos && said.find("parser") != std::string::npos;
}

std::string smallm_devices(const std::string& printed, const std::vector<Card>& cards) {
    // "2  NVIDIA GeForce RTX 5060 Ti  (graphics card, Vulkan, 16.6 GB of ...)"
    std::vector<std::pair<std::string, std::string>> rows;   // name, number
    std::string line;
    for (std::istringstream lines(printed); std::getline(lines, line);) {
        std::size_t digits = 0;
        while (digits < line.size() && std::isdigit(static_cast<unsigned char>(line[digits])) != 0) {
            ++digits;
        }
        const std::size_t name = line.find_first_not_of(' ', digits);
        const std::size_t end  = line.find("  (", digits);
        if (digits == 0 || name == std::string::npos || end == std::string::npos || end <= name) {
            continue;
        }
        rows.emplace_back(line.substr(name, end - name), line.substr(0, digits));
    }
    std::string out;
    for (const Card& card : cards) {
        // Two of one card share a name, and go in the order they are listed.
        const auto found = std::find_if(rows.begin(), rows.end(), [&card](const auto& row) {
            return row.first == card.name;
        });
        if (found == rows.end()) {
            return {};
        }
        out += (out.empty() ? "" : ",") + found->second;
        rows.erase(found);
    }
    return out;
}

}  // namespace detail

}  // namespace crucible::runner
