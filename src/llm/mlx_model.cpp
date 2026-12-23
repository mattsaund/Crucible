// SPDX-License-Identifier: MIT
//
// See mlx_model.hpp.
#include "crucible/llm/mlx_model.hpp"

#include <mutex>
#include <system_error>

#include "crucible/lab/pyenv.hpp"
#include "crucible/runner/format.hpp"
#include "crucible/util/subprocess.hpp"

namespace crucible::mlx {

bool is_model_dir(const std::filesystem::path& path) {
    const runner::Format format = runner::format_of(path);
    return format == runner::Format::Mlx || format == runner::Format::Safetensors;
}

std::string unavailable() {
#if defined(_WIN32)
    return "MLX does not run on Windows";
#else
    // Python is asked once for each install of the environment rather than
    // every minute: starting it to import mlx_lm takes a second or two on a
    // Mac, and the models list waits for the answer. Installing, repairing
    // or removing the environment rewrites its manifest, which asks again.
    static std::mutex                      mutex;
    static std::string                     answer;
    static std::filesystem::file_time_type stamp{};
    static bool                            known = false;
    const std::lock_guard<std::mutex> lock(mutex);

    std::error_code ec;
    const std::filesystem::path python = lab::pyenv::python();
    if (!std::filesystem::exists(python, ec)) {
        known = false;
        return "MLX runs in Crucible's Python environment, which is not installed "
               "-- install it in Settings, Training";
    }
    std::filesystem::file_time_type manifest =
        std::filesystem::last_write_time(lab::pyenv::manifest_file(), ec);
    if (ec) {
        manifest = {};
    }
    if (known && manifest == stamp) {
        return answer;
    }
    stamp = manifest;
    known = true;
    util::Subprocess probe;
    std::string error;
    if (!probe.start({python.string(), "-c", "import mlx_lm"}, {}, {}, error)) {
        answer = "Crucible's Python could not be started: " + error;
        return answer;
    }
    std::string line;
    while (probe.read_line(line)) {
    }
    answer = probe.wait() == 0
                 ? std::string()
                 : "Crucible's Python environment has no MLX in it. It is installed with "
                   "the training environment on a Mac with Apple Silicon";
    return answer;
#endif
}

}  // namespace crucible::mlx
