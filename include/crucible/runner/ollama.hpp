// SPDX-License-Identifier: MIT
//
// Giving Ollama a model that is a file on this disk.
//
// Ollama runs what is in a store of its own, where a file is named by the hash
// of what is in it. A GGUF somebody already has is linked in under that name,
// so nothing is copied, and Ollama is told to make a model of it.
#pragma once

#include <filesystem>
#include <functional>
#include <string>

namespace crucible::runner::ollama {

/// Put `model` into the store at `store` and make it the model called `name`
/// on the server at `base` ("http://127.0.0.1:1234"). What was linked in
/// before is let go of. False with `error` when it cannot be; "stopped" when
/// `cancel` said so.
bool tell_of(const std::string& base, const std::filesystem::path& store, const std::filesystem::path& model,
             const std::string& name, const std::function<bool()>& cancel, std::string& error);

namespace detail {

/// The hash of `model`, out of what is noted in the store when the file is as
/// it was then: reading twenty gigabytes takes a minute. Empty when it cannot
/// be read, or `cancel` said to stop.
std::string digest_of(const std::filesystem::path& model, const std::filesystem::path& store,
                      const std::function<bool()>& cancel);

/// `model` in the store as the file with `digest`, and none linked in before.
bool link_into(const std::filesystem::path& store, const std::filesystem::path& model, const std::string& digest,
               std::string& error);

}  // namespace detail

}  // namespace crucible::runner::ollama
