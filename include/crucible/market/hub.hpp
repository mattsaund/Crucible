// SPDX-License-Identifier: MIT
//
// Models to download, from Hugging Face.
//
// The Models tab: search the hub for models in a format there is a runtime
// for, see what each comes in -- the quantizations of a GGUF repository, the
// sibling repositories of an MLX or a Safetensors one, the branches of an
// EXL3 one -- and whether this machine can run it, then fetch it into the
// models folder. Read-only and unauthenticated, like lab/hub.hpp's search for
// base models: public repositories, no token, no account. A gated one says so
// rather than failing after the wait.
//
// The parsing is kept apart from the fetching, as in lab/hub.hpp: the shapes
// the hub returns are what break, and a canned reply in a test is the only way
// to check them without a network.
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "crucible/runner/format.hpp"
#include "crucible/util/model_name.hpp"

namespace crucible::market {

using runner::Format;
using runner::format_id;
enum class Sort { Best, Downloads, Likes, Updated };

/// The formats models are searched for in, in the order they are offered.
const std::vector<Format>& formats();
Format                     format_from_id(std::string_view id);   ///< one of formats(), GGUF for any other
std::string_view sort_id(Sort sort);         ///< "best", "downloads", "likes", "updated"
Sort             sort_from_id(std::string_view id);

/// One repository, as a search or its own page describes it.
struct Listing {
    std::string   id;              ///< "unsloth/Qwen3.8-27B-GGUF"
    std::string   author;          ///< the part before the slash
    std::string   name;            ///< the part after it
    std::uint64_t downloads = 0;   ///< the hub's count, the last month's
    std::uint64_t likes     = 0;
    std::uint64_t trending  = 0;   ///< the hub's "in use now" score; 0 for most
    std::string   updated;         ///< when it last changed, ISO 8601
    double        params_b  = 0;   ///< billions; from the weights' own count, else the name
    std::string   architecture;    ///< "qwen35", from a GGUF's metadata
    std::uint64_t context   = 0;   ///< a GGUF's trained context length
    std::string   pipeline;        ///< "text-generation", "image-text-to-text"
    bool          vision    = false;  ///< reads pictures
    bool          tools     = false;  ///< its chat template takes tool calls
    bool          reasoning = false;  ///< its chat template has a place for thinking
    bool          gated     = false;  ///< needs a license accepted in a browser first
    std::string   license;            ///< "apache-2.0"
    std::string   base_model;         ///< what its card says it was made from: "Qwen/Qwen3-8B"
    std::string   thumbnail;          ///< the picture its card names for it, as the card names it:
                                      ///< a file of the repository, "logo.png", or an address
};

/// A page of a search, and where the next one is.
struct Page {
    std::vector<Listing> listings;
    std::string          next;     ///< the URL of the next page, empty at the end
};

/// The URL a first page is asked for.
std::string search_url(std::string_view query, Format format, Sort sort, int limit);

/// What a search answered, as listings. Tolerant: a field the hub drops or
/// adds must not empty the list. The hub's Safetensors models are more than
/// the ones to talk to in that format: MLX's and EXL3's are kept in the same
/// files, and an adapter is no model by itself. Those are left out.
Page parse_search(std::string_view json_text, std::string_view link_header, Format format = Format::Gguf);

/// "Best match": the hub's own order puts what is in use now first, and
/// leaves everything else -- nearly all of a narrow search -- in no order at
/// all. This keeps the first and orders the rest by how much each is used.
void rank_best(std::vector<Listing>& listings);

/// The next page's URL out of a Link header, or empty.
std::string next_from_link(std::string_view link_header);

/// Ask for one page. `url` is search_url's, or a Page::next.
bool search(const std::string& url, Page& out, std::string& error);

/// One file in a repository.
struct File {
    std::string   path;            ///< inside the repository: "BF16/x-00001-of-00002.gguf"
    std::uint64_t bytes = 0;
    std::string   sha256;          ///< the hub's digest of it, for a file kept in LFS; else empty
};

/// One thing to download: a GGUF quantization -- a file, or a split set, with
/// the vision projector beside it when there is one -- or a LiteRT file, or a
/// whole repository, or one branch of it.
struct Option {
    std::string       name;        ///< "Q4_K_M", "4bit", "BF16", "4.0bpw"
    std::string       repo;        ///< where its files are
    std::string       revision;    ///< the branch they are on, or empty for the main one
    std::vector<File> files;       ///< what is fetched
    std::uint64_t     bytes = 0;   ///< all of it
    std::string       method;      ///< how its weights were rounded off, as its config.json calls it: "awq"
};

/// A repository's own page: its listing, and what it can be downloaded as.
struct Detail {
    Listing             listing;
    std::vector<Option> options;   ///< smallest first
};

/// The URL of a repository's page, with every file's size: the main branch's,
/// or `revision`'s.
std::string model_url(std::string_view id, std::string_view revision = {});

/// A repository's page, read. Its options are a GGUF repository's quants and a
/// LiteRT one's files; for the others the repository itself is the one option,
/// or none when it holds no model in that format, and its siblings or its
/// branches are asked for separately.
Detail parse_model(std::string_view json_text, Format format);

/// A GGUF repository's files as options: one per quantization, a split set
/// as one, smallest first. Projectors (mmproj) go with every option; an
/// importance matrix or a draft model is not an option.
std::vector<Option> gguf_options(std::string_view repo, const std::vector<File>& files);

using model_name::quant_of;

/// An MLX repository's files, as the one option it is: everything but the
/// card and its pictures.
Option mlx_option(std::string_view repo, const std::vector<File>& files);

/// A repository of Safetensors, as the one option it is: the weights and what
/// goes with them at the top of it, which is where whatever runs one looks. A
/// second copy of them, in a folder or in Mistral's own layout, is left. No
/// files when there are no weights.
Option folder_option(std::string_view repo, const std::vector<File>& files);

/// A repository of OpenVINO's, as the one option it is, called by how its name
/// says it was rounded off: "int4". No files when there is no model, or none
/// that comes with its tokenizer: OpenVINO runs no other.
Option openvino_option(std::string_view repo, const std::vector<File>& files);

/// A repository of LiteRT models as options: one for each file, by what sets
/// its name apart, smallest first. The ones made for a telephone's chip, for a
/// browser or for anything but a chat are left out.
std::vector<Option> litert_options(std::string_view repo, const std::vector<File>& files);

/// "Qwen3-8B-GPTQ-Int4" is "Qwen3-8B", and what it was rounded off to is
/// "GPTQ-Int4": the two halves of a repository's name.
std::pair<std::string, std::string> split_quant(std::string_view name);

/// Where a repository's branches are listed, and the names of them, without
/// the main one. An EXL3 repository keeps each of its sizes on one.
std::string              branches_url(std::string_view id);
std::vector<std::string> parse_branches(std::string_view json_text);

/// Ask for a repository's page, and for what else it comes in: an MLX, a
/// Safetensors or an OpenVINO one's siblings in other quantizations, which are
/// repositories by the same author, named alike but for the bits, and an EXL3
/// one's branches.
bool model(std::string_view id, Format format, Detail& out, std::string& error);

/// A repository's README, as its author wrote it.
std::string readme_url(std::string_view id);
bool readme(std::string_view id, std::string& out, std::string& error);

/// What this machine has for a model to live in.
struct Machine {
    std::uint64_t vram  = 0;       ///< every GPU's memory, less what a desktop keeps
    std::uint64_t ram   = 0;       ///< the machine's memory
    int           gpus  = 0;
    bool          apple = false;   ///< Apple silicon: one memory, and MLX runs here
    std::uint64_t largest = 0;     ///< the memory of the largest of the GPUs
};

/// How whatever runs a format here uses what there is.
struct Runs {
    bool divides   = true;    ///< a model between cards, and the rest of it on the processor
    bool card_only = false;   ///< and nothing on the processor alone
};

/// Asked of the devices the runtimes registered and of the system.
Machine this_machine();

/// One card more, with `memory` in all, less what it keeps for itself.
void add_card(Machine& machine, std::uint64_t memory);

/// Whether a download of `bytes` will run here: all of it on the GPUs, some
/// of it on the processor, only on the processor, not at all, or -- MLX
/// anywhere but a Mac -- not on this machine. Nowhere is for a format or a
/// quantization that nothing for this machine runs, whatever the size.
enum class Fit { Gpu, Partial, Cpu, TooLarge, MacOnly, Nowhere };
std::string_view fit_id(Fit fit);    ///< "gpu", "partial", "cpu", "large", "mac", "none"
Fit fit(std::uint64_t bytes, Format format, const Machine& machine, const Runs& runs = {});

/// Where a repository is downloaded to: the models folder, its author, its
/// name -- the way LM Studio lays a folder out, which the catalog reads. One
/// of its branches goes beside it, "Qwen3-8B-exl3-4.0bpw": each is a model.
std::filesystem::path destination(const std::filesystem::path& models_dir, std::string_view repo,
                                  std::string_view revision = {});

/// Where one of an option's files lands. A GGUF's subfolders are dropped, so
/// a split set's parts sit together where llama.cpp looks for them, and a
/// LiteRT file's; the others keep the repository's own layout.
std::filesystem::path landing(const std::filesystem::path& folder, const File& file, Format format);

/// The URL a file is fetched from.
std::string file_url(std::string_view repo, std::string_view path, std::string_view revision = {});

// --- where a model file came from ---------------------------------------------
//
// A benchmark result goes on the public board only for a model anybody can
// fetch, so before one is posted its file is looked for here by its SHA-256
// (see api/methods_bench.cpp). The board checks the same thing again.

/// A repository as its files describe it.
struct Repository {
    std::string       id;             ///< the hub's own name for it, whatever name it was asked by
    bool              open = false;   ///< public and not disabled: anybody may fetch from it
    std::vector<File> files;          ///< every file, with its size and, kept in LFS, its SHA-256
};

/// The URL a repository's files are asked for at: only those, the name and
/// whether it is open.
std::string repository_url(std::string_view id);

/// What that URL answered, read. An empty id when it was not a repository.
Repository parse_repository(std::string_view json_text);

/// The name, in `files`, of the model whose SHA-256 is `sha256` and whose size
/// is `bytes`, or empty when none is. A split GGUF is hashed from its first
/// part and its size is that of all its parts, which sit beside the first.
/// `prefer` is the name the file has here, chosen when two files match.
std::string matching_file(const std::vector<File>& files, std::string_view sha256, std::uint64_t bytes,
                          std::string_view prefer);

/// What to search the hub for to find a GGUF file's repository: its name
/// without the extension, a split set's part number or the quantization,
/// "gpt-oss-20b" for "gpt-oss-20b-MXFP4.gguf". Repositories are named for the
/// model and their files for the model and the quantization.
std::string search_name(std::string_view file);

/// Where a model file is public on the hub.
struct Found {
    std::string repo;   ///< as the hub spells it; empty when no public file matched
    std::string file;   ///< the file's name there
};

/// Look for a model file on the hub by its SHA-256 and size: in `hint` first,
/// the repository its folder is named for, then in the few most downloaded
/// GGUF repositories a search for its name finds. False, with `error`, only
/// when the hub could not be asked. A file found nowhere is an empty
/// `out.repo`.
bool find_public(std::string_view hint, std::string_view file, std::string_view sha256, std::uint64_t bytes,
                 Found& out, std::string& error);

}  // namespace crucible::market
