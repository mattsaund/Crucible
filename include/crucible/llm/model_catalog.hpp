// SPDX-License-Identifier: MIT
// The models directory: one folder holding every GGUF, with the config saying
// which file plays which role.
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace crucible {

/// One model in the models directory: a GGUF file, or a folder holding an
/// MLX model.
struct ModelFile {
    /// What the config stores: the path inside the models directory, which is
    /// the file name for one at the top and "publisher/model" for one a level
    /// or two down, the way LM Studio lays a folder out.
    std::string           name;
    std::filesystem::path path;   ///< absolute path on disk
    std::uintmax_t        bytes = 0;
    std::string           format = "gguf";   ///< as runner::format_id says it: "gguf", "mlx", "safetensors", "exl3"

    /// "4.1 GB", for the picker.
    std::string size_label() const;
};

/// Every model in `dir`, sorted by name: each *.gguf, and each folder that is
/// a model of a format some runtime reads (see runner/format.hpp) -- in `dir`
/// itself and up to two folders down, which is where LM Studio and the Hugging Face cache put them. Hidden
/// folders are not looked in. A missing or unreadable directory yields an
/// empty list rather than an error: an empty models folder is a normal
/// first-run state, not a failure.
std::vector<ModelFile> scan_models(const std::filesystem::path& dir);

/// Why `dir` cannot be listed, or empty when it can. scan_models reads a
/// folder it may not open as an empty one, which is right for the list; this
/// is for saying so: a folder macOS has kept Crucible out of looks exactly
/// like a folder with nothing in it.
std::string models_dir_problem(const std::filesystem::path& dir);

/// Turn a config reference into an absolute path.
///
/// A bare file name ("physics-q4.gguf") is looked up inside the models
/// directory, which is the normal case. A reference starting with `/` or `~`
/// is used as-is, so a model can still live anywhere on the system without
/// being moved into the folder.
std::filesystem::path resolve_model_ref(const std::filesystem::path& models_dir,
                                        std::string_view reference);

/// Which of `files`, the names in a model's folder, is the projector `model`
/// reads pictures through, or empty: a GGUF with "mmproj" in its name, the way
/// vision models are published and LM Studio lays them out.
///
/// In a folder of one model, whichever is there. In a folder of several, one
/// that names this model rather than another. The best match used to be taken
/// however poor, and each text model loaded a stranger's projector for a
/// second, to be told it was of another size, or, where the sizes happened to
/// agree, to answer about pictures it could not see.
std::string projector_of(const std::string& model, const std::vector<std::string>& files);

/// True when `reference` names a file inside the models directory rather than
/// pointing somewhere else on disk.
bool is_bare_name(std::string_view reference);

}  // namespace crucible
