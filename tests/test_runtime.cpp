// SPDX-License-Identifier: MIT
//
// The runtime underneath: which backends are available, what shape a model
// file turns out to be, and the resource monitor.
#include "test_helpers.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <optional>
#include <fstream>
#include <thread>

#include "crucible/lab/mlx_runtime.hpp"
#include "crucible/lab/pyenv.hpp"
#include "crucible/llm/model_host.hpp"
#include "crucible/llm/weights.hpp"
#include "crucible/runtime/llama_versions.hpp"
#include "crucible/util/gguf.hpp"
#include "crucible/util/platform.hpp"
#include "crucible/runtime/builder.hpp"

// ---------------------------------------------------------------------------
// Backends
// ---------------------------------------------------------------------------

TEST(the_backend_table_is_indexed_by_the_enum) {
    const auto& backends = all_backends();
    CHECK_EQ(backends.size(), kBackendCount);
    for (std::size_t i = 0; i < backends.size(); ++i) {
        // backend_info() indexes straight into the array, so a table written
        // out of order would silently return the wrong entry for every lookup.
        CHECK_EQ(static_cast<std::size_t>(backends[i].kind), i);
    }
}

TEST(every_backend_has_a_unique_id_and_round_trips) {
    for (const BackendInfo& info : all_backends()) {
        const auto parsed = backend_from_id(info.id);
        CHECK(parsed.has_value());
        CHECK_EQ(static_cast<int>(*parsed), static_cast<int>(info.kind));
        CHECK(!info.name.empty());
        CHECK(!info.blurb.empty());
        CHECK(!info.cmake_option.empty());
    }
    CHECK(!backend_from_id("opencl").has_value());
    CHECK(!backend_from_id("").has_value());
}

TEST(ggml_calls_the_metal_backend_something_else_entirely) {
    // ggml registers it as "MTL", not "Metal". Matching on the id would leave
    // an installed Metal runtime reported as inactive for ever, with its
    // devices working perfectly the whole time -- a wrong panel over a working
    // machine, which is the kind of bug nobody thinks to look for.
    CHECK(backend_from_reg_name("MTL").has_value());
    CHECK_EQ(static_cast<int>(*backend_from_reg_name("MTL")),
             static_cast<int>(BackendKind::Metal));
    CHECK(!backend_from_reg_name("Metal").has_value());  // ggml never says this

    // And every entry's registry name resolves to itself, so a future backend
    // cannot be added with the field left at whatever looked plausible.
    for (const BackendInfo& info : all_backends()) {
        const auto parsed = backend_from_reg_name(info.reg_name);
        CHECK(parsed.has_value());
        if (parsed) {
            CHECK_EQ(static_cast<int>(*parsed), static_cast<int>(info.kind));
        }
    }
}

TEST(a_backend_the_platform_cannot_have_is_not_offered) {
    // Metal exists only on Apple hardware; CUDA has not existed on macOS since
    // 2018. Listing either in the wrong place offers a build that cannot
    // succeed, which is worse than not offering it.
#ifdef __APPLE__
    CHECK(backend_available_here(BackendKind::Metal));
    CHECK(!backend_available_here(BackendKind::Cuda));
#else
    CHECK(!backend_available_here(BackendKind::Metal));
    CHECK(backend_available_here(BackendKind::Cuda));
#endif
    // These two run anywhere, and the CPU one has to: nothing loads without it.
    CHECK(backend_available_here(BackendKind::Cpu));
    CHECK(backend_available_here(BackendKind::Vulkan));
}

TEST(the_install_hint_names_a_package_manager_this_machine_has) {
    // The field it reads from is chosen by what is on PATH rather than assumed,
    // because telling a Fedora user to run apt is worse than telling them
    // nothing at all. Whichever manager this machine has, the hint has to name
    // it and the packages have to be the ones for it.
    const std::string cuda = install_hint(backend_info(BackendKind::Cuda));
    if (!cuda.empty()) {
        const BackendInfo& info = backend_info(BackendKind::Cuda);
        const bool apt    = cuda == "sudo apt install " + std::string(info.apt_packages);
        const bool dnf    = cuda == "sudo dnf install " + std::string(info.dnf_packages);
        const bool pacman = cuda == "sudo pacman -S " + std::string(info.pacman_packages);
        CHECK(apt || dnf || pacman);
    }

    // Metal names no package anywhere: it arrives with the Xcode command line
    // tools, which Homebrew itself requires, so anyone who could run the
    // suggestion already has what it would install.
    CHECK(install_hint(backend_info(BackendKind::Metal)).empty());
}

TEST(a_failed_configure_names_what_cmake_could_not_find) {
    // As this machine's Vulkan configure said it, before vulkan-headers.
    const std::vector<std::string> log{
        "-- Found OpenMP: TRUE (found version \"5.2\")",
        "CMake Error at /usr/share/cmake/Modules/FindPackageHandleStandardArgs.cmake:290 (message):",
        "  Could NOT find Vulkan (missing: Vulkan_INCLUDE_DIR) (found version \"\")",
        "-- Configuring incomplete, errors occurred!",
    };
    CHECK_EQ(missing_from_log(log), std::string("Vulkan"));
    CHECK(missing_from_log({"-- Configuring done", "error: something else entirely"}).empty());
    // The last one is the one that stopped it.
    CHECK_EQ(missing_from_log({"  Could NOT find OpenSSL", "  Could NOT find CUDAToolkit: nvcc"}),
             std::string("CUDAToolkit"));
    // Status lines are not it: llama.cpp looks for Git and OpenMP every time,
    // and a compile that failed for another reason was told to install Git.
    CHECK(missing_from_log({"-- Could NOT find Git (missing: GIT_EXECUTABLE)",
                            "-- Could NOT find OpenMP_C (missing: OpenMP_C_FLAGS)",
                            "error: 'x' was not declared in this scope"}).empty());
}

TEST(ggml_registry_names_map_onto_backends_whatever_their_case) {
    // ggml reports "CUDA" and "Vulkan"; the ids are lower case. Getting this
    // wrong would make every installed runtime report itself as inactive.
    CHECK(backend_from_reg_name("CUDA").has_value());
    CHECK_EQ(static_cast<int>(*backend_from_reg_name("CUDA")),
             static_cast<int>(BackendKind::Cuda));
    CHECK_EQ(static_cast<int>(*backend_from_reg_name("Vulkan")),
             static_cast<int>(BackendKind::Vulkan));
    CHECK_EQ(static_cast<int>(*backend_from_reg_name("CPU")),
             static_cast<int>(BackendKind::Cpu));
    CHECK(!backend_from_reg_name("BLAS").has_value());
}

TEST(a_runtime_built_against_another_llama_cpp_is_reported_as_stale) {
    // Runtimes outlive the Crucible that built them: they survive an uninstall
    // that keeps your data, and a reinstall from newer source lands on top of
    // them. ggml is not ABI-stable across releases, so one built for a
    // different tag loads and then crashes on the first tensor.
    TempDir temp;
    const ScopedDataHome scoped(temp.path());

    const std::filesystem::path runtimes = paths::backends_dir();
    std::filesystem::create_directories(runtimes);
    // Vulkan, and named the way this platform names a module. CUDA is not
    // offered on a Mac at all, so a fake CUDA module there is never looked at;
    // and libggml-*.so is not a name Windows loads.
    const std::string module = std::string(module_prefix()) + "vulkan"
                             + std::string(module_suffix());
    { std::ofstream out(runtimes / module); out << "not really a module"; }

    const auto status_for = [&](BackendKind kind) {
        for (const RuntimeStatus& status : RuntimeRegistry::scan()) {
            if (status.kind == kind) {
                return status;
            }
        }
        return RuntimeStatus{};
    };

    // The tag this binary wants: recorded, so not stale.
    {
        std::ofstream manifest(runtimes / "manifest.json");
        manifest << R"({"vulkan":{"llama_tag":")"
                 << RuntimeStatus::required_llama_tag() << R"("}})";
    }
    CHECK(status_for(BackendKind::Vulkan).installed);
    CHECK(!status_for(BackendKind::Vulkan).stale);

    // Some other tag: stale, and the message needs the tag to name it.
    {
        std::ofstream manifest(runtimes / "manifest.json");
        manifest << R"({"vulkan":{"llama_tag":"b0001"}})";
    }
    CHECK(status_for(BackendKind::Vulkan).stale);
    CHECK_EQ(status_for(BackendKind::Vulkan).llama_tag, std::string("b0001"));

    // No manifest entry at all means "cannot tell", which is not a reason to
    // tell someone their working runtime is broken.
    {
        std::ofstream manifest(runtimes / "manifest.json");
        manifest << "{}";
    }
    CHECK(status_for(BackendKind::Vulkan).installed);
    CHECK(!status_for(BackendKind::Vulkan).stale);

    // And a backend with no module is never stale, whatever the manifest says.
    CHECK(!status_for(BackendKind::Cpu).installed);
    CHECK(!status_for(BackendKind::Cpu).stale);
}

TEST(a_stale_runtime_stays_closed_at_startup) {
    // ggml turns a module from another llama.cpp away, but a module can stay
    // in memory once opened, and the new one downloaded over it gets that copy
    // back. Opened at startup, an update's runtimes did not load until a
    // restart.
    TempDir temp;
    const ScopedDataHome scoped(temp.path());

    const std::filesystem::path runtimes = paths::backends_dir();
    std::filesystem::create_directories(runtimes);
    for (const char* id : {"vulkan", "cpu"}) {
        std::ofstream out(runtimes / (std::string(module_prefix()) + id + std::string(module_suffix())));
        out << "not really a module";
    }
    const auto opened = [](BackendKind kind) {
        for (const BackendKind listed : RuntimeRegistry::loadable()) {
            if (listed == kind) {
                return true;
            }
        }
        return false;
    };

    {
        std::ofstream manifest(runtimes / "manifest.json");
        manifest << R"({"vulkan":{"llama_tag":"b0001"},"cpu":{"llama_tag":")"
                 << RuntimeStatus::required_llama_tag() << R"("}})";
    }
    CHECK(!opened(BackendKind::Vulkan));
    CHECK(opened(BackendKind::Cpu));

    // Unrecorded is "cannot tell", and a runtime nobody can judge still loads.
    {
        std::ofstream manifest(runtimes / "manifest.json");
        manifest << "{}";
    }
    CHECK(opened(BackendKind::Vulkan));

    // The GPUs first, then the CPU: the order ggml lists devices in.
    const std::vector<BackendKind> order = RuntimeRegistry::loadable();
    CHECK_EQ(order.size(), std::size_t{2});
    CHECK_EQ(static_cast<int>(order.front()), static_cast<int>(BackendKind::Vulkan));
    CHECK_EQ(static_cast<int>(order.back()), static_cast<int>(BackendKind::Cpu));
}

TEST(runtimes_are_loaded_and_listed_on_several_threads_at_once) {
    // ggml keeps its devices in a plain list that a load appends to. Loads
    // come from the engine's thread at startup and the builder's after an
    // install, while Setup, the API's workers and the window list the cards;
    // all of it goes through one lock, which is not one a thread may take
    // twice. Taken twice, this would hang, or end the run with an exception
    // from a thread.
    TempDir temp;
    const ScopedDataHome scoped(temp.path());
    const std::filesystem::path runtimes = paths::backends_dir();
    std::filesystem::create_directories(runtimes);
    {
        std::ofstream out(runtimes / (std::string(module_prefix()) + "vulkan" + std::string(module_suffix())));
        out << "not really a module";
    }

    // A module that is not one is a line in the log every time it is tried.
    llama_log_set([](ggml_log_level, const char*, void*) {}, nullptr);
    std::atomic<int> rounds{0};
    std::vector<std::thread> threads;
    for (int thread = 0; thread < 4; ++thread) {
        threads.emplace_back([thread, &rounds] {
            for (int round = 0; round < 25; ++round) {
                std::string error;
                switch ((thread + round) % 5) {
                    case 0:  RuntimeRegistry::load_all(); break;
                    case 1:  RuntimeRegistry::activate(BackendKind::Vulkan, error); break;
                    case 2:  RuntimeRegistry::scan(); break;
                    case 3:  compute_devices(); break;
                    default: RuntimeRegistry::devices(); break;
                }
                ++rounds;
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    llama_log_set(nullptr, nullptr);

    CHECK_EQ(rounds.load(), 100);
    // And the copy is ggml's list, place for place.
    const std::vector<ggml_backend_dev_t> listed = RuntimeRegistry::devices();
    CHECK_EQ(listed.size(), ggml_backend_dev_count());
    for (std::size_t i = 0; i < listed.size(); ++i) {
        CHECK(listed[i] == ggml_backend_dev_get(i));
    }
}

TEST(a_runtime_arriving_during_a_load_waits_and_the_load_reads_on) {
    // A model's load holds ggml's lists still for as long as it takes, since
    // llama.cpp walks them all through it, and a runtime that arrives then is
    // registered once the load is over. The load asks for the devices again
    // inside its own hold, and that must not take the lock a second time: on
    // a Mac and on Windows a second read waits behind a runtime that is
    // waiting for the first, and the load would wait for itself for good.
    TempDir temp;
    const ScopedDataHome scoped(temp.path());
    const std::filesystem::path runtimes = paths::backends_dir();
    std::filesystem::create_directories(runtimes);
    {
        std::ofstream out(runtimes / (std::string(module_prefix()) + "vulkan" + std::string(module_suffix())));
        out << "not really a module";
    }
    llama_log_set([](ggml_log_level, const char*, void*) {}, nullptr);

    std::atomic<bool> answered{false};
    std::thread       arriving;
    {
        const RuntimeRegistry::Reading loading;   // what a model's load holds
        arriving = std::thread([&answered] {
            std::string error;
            RuntimeRegistry::activate(BackendKind::Vulkan, error);
            answered = true;
        });
        // Time for it to reach the lock and wait there, the state the reads
        // below must not be caught in. Nothing is decided by the time: on a
        // slower machine this only tests less.
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        RuntimeRegistry::devices();
        compute_devices();
        {
            const RuntimeRegistry::Reading again;
        }
        CHECK(!answered.load());

        // Asked for on the loading thread itself, a runtime is refused rather
        // than waited for: the wait would be for this same load.
        std::string error;
        CHECK(!RuntimeRegistry::activate(BackendKind::Vulkan, error));
        CHECK(!error.empty());
        CHECK(!answered.load());
    }
    arriving.join();
    CHECK(answered.load());
    llama_log_set(nullptr, nullptr);
}

TEST(a_model_in_system_memory_needs_room_beside_the_ones_there) {
    constexpr std::uint64_t kGb = 1ULL << 30;
    // 46 GB, 6 in use, nothing resident: a 13 GB model fits.
    CHECK(memory_has_room(13 * kGb, 0, 0, 6 * kGb, 46 * kGb));
    // The headroom is a tenth of the memory, never under 2 GB: 16 GB with 4
    // in use holds a 9 GB model and not an 11 GB one.
    CHECK(memory_has_room(9 * kGb, 0, 0, 4 * kGb, 16 * kGb));
    CHECK(!memory_has_room(11 * kGb, 0, 0, 4 * kGb, 16 * kGb));
    // Two mapped models the kernel counts as free: 32 GB with 8 in use says
    // a 10 GB model fits, and beside the 20 GB already resident it does not.
    CHECK(memory_has_room(10 * kGb, 0, 0, 8 * kGb, 32 * kGb));
    CHECK(!memory_has_room(10 * kGb, 20 * kGb, 0, 8 * kGb, 32 * kGb));
    // What is let go first counts as free: 24 GB of 32 in use, 10 of it a
    // model that goes, holds a 10 GB one.
    CHECK(!memory_has_room(10 * kGb, 0, 0, 24 * kGb, 32 * kGb));
    CHECK(memory_has_room(10 * kGb, 0, 10 * kGb, 24 * kGb, 32 * kGb));
    // A machine whose memory cannot be read is not said to have room.
    CHECK(!memory_has_room(kGb, 0, 0, 0, 0));
}

TEST(the_page_cache_says_how_much_of_a_file_it_holds_where_it_can) {
    TempDir dir;
    const std::filesystem::path file = dir.path() / "model.gguf";
    {
        std::ofstream out(file, std::ios::binary);
        out << std::string(1U << 20, 'x');
    }
    const double share = cached_share(file.string());
#if defined(_WIN32)
    // Windows has nothing to ask.
    CHECK(share < 0.0);
#else
    // Just written, so held, whatever the page size.
    CHECK(share > 0.5);
    CHECK(share <= 1.0);
#endif
    // Nothing is said of a file that is not there, or is empty.
    CHECK(cached_share((dir.path() / "missing.gguf").string()) < 0.0);
    { std::ofstream empty(dir.path() / "empty.gguf"); }
    CHECK(cached_share((dir.path() / "empty.gguf").string()) < 0.0);
}

TEST(a_cold_file_is_read_the_fastest_way_this_system_has) {
    TempDir dir;
    const std::filesystem::path file = dir.path() / "model.gguf";
    {
        std::ofstream out(file, std::ios::binary);
        out << std::string(1U << 20, 'x');
    }
    ModelParams params;
    params.path = file.string();
    ComputeDevice card;
    card.is_gpu       = true;
    card.backend      = "CUDA";
    card.memory_total = card.memory_free = 8ULL << 30;
    card.link_gbps    = 31.5;   // sixteen lanes, faster than any disk
    std::vector<ComputeDevice> gpus{card};

    // All of it on the cards, it is Crucible's to read, cold or not, over any
    // link and any backend. Not one on the processor.
    if (weights::available()) {
        CHECK(reading_for(params, gpus, 0.0) == FileRead::Own);
        CHECK(reading_for(params, gpus, 0.9) == FileRead::Own);
        CHECK(reading_for(params, gpus, -1.0) == FileRead::Own);
        params.on_processor = true;
        CHECK(reading_for(params, gpus, 0.0) != FileRead::Own);
        params.on_processor = false;
        params.split_mode   = "row";
        CHECK(reading_for(params, gpus, 0.0) != FileRead::Own);
        params.split_mode = "layer";
        CHECK(reading_for(params, {}, 0.0) != FileRead::Own);
    }

    // With some of its layers left to the processor, it is llama.cpp's.
    params.n_gpu_layers = 3;

    // Cold, over a fast link, it is mapped, with readers ahead of it wherever
    // a mapped load reads the file from one thread. Windows reads it ahead
    // itself.
#if defined(_WIN32)
    CHECK(reading_for(params, gpus, 0.0) == FileRead::Mapped);
#else
    CHECK(reading_for(params, gpus, 0.0) == FileRead::Prefetched);
#endif
    // Mostly cached, or where the cache cannot be asked, it is mapped as it was.
    CHECK(reading_for(params, gpus, 0.9) == FileRead::Mapped);
    CHECK(reading_for(params, gpus, -1.0) == FileRead::Mapped);

    // Over a link slower than the disk, past the cache, but only where
    // llama.cpp's direct I/O goes past it.
    gpus[0].link_gbps = 0.01;
#if defined(__linux__)
    CHECK(reading_for(params, gpus, 0.0) == FileRead::Direct);
#elif defined(__APPLE__)
    CHECK(reading_for(params, gpus, 0.0) == FileRead::Prefetched);
#else
    CHECK(reading_for(params, gpus, 0.0) == FileRead::Mapped);
#endif
    // Never on Vulkan, whose wait on an upload does not return, nor for a
    // model on the processor.
    gpus[0].backend = "Vulkan";
    CHECK(reading_for(params, gpus, 0.0) != FileRead::Direct);
    gpus[0].backend     = "CUDA";
    params.on_processor = true;
    CHECK(reading_for(params, gpus, 0.0) != FileRead::Direct);
}

TEST(a_roomier_load_of_the_same_file_replaces_the_copy_nobody_is_using) {
    // Only where a model is named: CRUCIBLE_TEST_MODEL, a small GGUF, with a
    // runtime installed that loads it. A chat's model wanted by a build's
    // agent with more room is loaded again; the copy with less room, which
    // nobody is using, goes rather than stay beside it.
    const char* named = std::getenv("CRUCIBLE_TEST_MODEL");
    if (named == nullptr || *named == '\0') {
        return;
    }
    TempDir dir;
    ModelHost host(dir.path() / "llama.log");
    ModelParams params;
    params.model = named;
    params.path  = named;
    params.n_ctx = 2048;
    std::string error;
    CHECK(host.acquire_expert("chat", params, {}, {}, error) != nullptr);
    ModelParams roomier = params;
    roomier.n_ctx_most  = 4096;
    // Said beforehand, as the engine asks it before it says a load is under
    // way. It is in memory for what it was loaded as, and a load for more
    // room, unless somebody is using the copy there, which is then the one
    // given.
    CHECK(host.resident_for("chat", params));
    CHECK(!host.resident_for("agent", roomier));
    CHECK(host.resident_for("agent", roomier, [&params](const std::string& path) { return path == params.path; }));
    CHECK(host.acquire_expert("agent", roomier, {}, {}, error) != nullptr);
    CHECK_EQ(host.expert_count(), std::size_t{1});
    // The roomier copy does for both.
    CHECK(host.resident_for("agent", roomier));
    CHECK(host.resident_for("chat", params));
    llama_log_set(nullptr, nullptr);
}

TEST(a_model_load_holds_off_a_runtime_until_it_is_over) {
    // Only where a model is named: CRUCIBLE_TEST_MODEL, a small GGUF, with a
    // runtime installed that loads it. A load used to walk ggml's lists with
    // nothing held, and a runtime registered meanwhile moved them under it.
    // Now one arriving halfway waits for the load to end, which is asked here
    // from inside the load itself, between two of its tensors.
    const char* named = std::getenv("CRUCIBLE_TEST_MODEL");
    if (named == nullptr || *named == '\0') {
        return;
    }
    TempDir dir;
    ModelHost host(dir.path() / "llama.log");
    ModelParams params;
    params.model = named;
    params.path  = named;
    params.n_ctx = 2048;

    std::atomic<bool> answered{false};
    bool              asked  = false;
    bool              during = false;
    std::thread       arriving;
    const CancelCallback halfway = [&] {
        if (!asked) {
            asked    = true;
            arriving = std::thread([&answered] {
                // ggml's lists to itself, as a runtime's registration takes them.
                RuntimeRegistry::init_llama();
                answered = true;
            });
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            during = answered.load();
        }
        return false;
    };
    std::string error;
    const LoadedModel* model = host.acquire_expert("probe", params, {}, halfway, error);
    if (arriving.joinable()) {
        arriving.join();
    }
    CHECK(model != nullptr);
    if (model == nullptr) {
        std::printf("      %s\n", error.c_str());
    }
    CHECK(asked);
    CHECK(!during);
    CHECK(answered.load());
    llama_log_set(nullptr, nullptr);
}

TEST(the_cpu_backend_is_the_one_every_other_runtime_needs) {
    // llama.cpp throws "no CPU backend found" whatever GPU is installed, which
    // is why the builder brings this one along with a CUDA or Vulkan install.
    CHECK(backend_info(BackendKind::Cpu).required);
    CHECK(!backend_info(BackendKind::Cuda).required);
    CHECK(!backend_info(BackendKind::Vulkan).required);
}

TEST(removing_a_runtime_that_is_not_installed_says_so) {
    // Scoped, and it has to be: RuntimeRegistry::remove deletes files under
    // the XDG data directory. Without this the test reaches into the runtimes
    // of whoever is running the suite and removes the one it is asking about.
    TempDir temp;
    const ScopedDataHome scoped(temp.path());

    // Every runtime can be removed now, including the CPU one -- an install
    // with no runtimes at all is the state a fresh install starts in.
    std::string error;
    CHECK(!RuntimeRegistry::remove(BackendKind::Cuda, error));
    CHECK(error.find("not installed") != std::string::npos);
}

TEST(only_multi_device_backends_advertise_gpu_splitting) {
    CHECK(!backend_info(BackendKind::Cpu).multi_device);
    CHECK(backend_info(BackendKind::Cuda).multi_device);
    CHECK(backend_info(BackendKind::Vulkan).multi_device);
}

// ---------------------------------------------------------------------------
// Model shape
//
// The GPU split and the "Dedicated VRAM only" check both need to know how much
// room a model will want before it is loaded. Both used to guess at it; these
// pin the arithmetic that replaced the guess.
// ---------------------------------------------------------------------------

TEST(kv_cache_grows_with_the_context_it_is_asked_for) {
    ModelShape shape;
    shape.known        = true;
    shape.layers       = 32;
    shape.kv_per_token = 1024;

    CHECK_EQ(shape.kv_bytes(1000), std::uint64_t{1024 * 1000});
    // Twice the context is twice the cache, which is the whole reason the
    // context size is the number worth suggesting when a model will not fit.
    CHECK_EQ(shape.kv_bytes(2000), 2 * shape.kv_bytes(1000));
    CHECK_EQ(shape.kv_bytes(0), std::uint64_t{0});
}

TEST(a_model_with_no_readable_attention_shape_claims_no_cache) {
    // Better to under-state a cache we could not measure than to refuse a
    // model on the strength of a number we invented.
    ModelShape shape;
    shape.known = true;
    CHECK_EQ(shape.kv_bytes(8192), std::uint64_t{0});
}

TEST(the_compute_allowance_follows_the_vocabulary_and_the_batch) {
    // The logits buffer is the large part, and it is vocabulary times batch.
    ModelShape small;
    small.vocab = 32000;
    ModelShape large;
    large.vocab = 151936;

    CHECK(large.compute_bytes(512) > small.compute_bytes(512));
    CHECK(small.compute_bytes(1024) > small.compute_bytes(512));
    // A batch of zero is not a reason to return nothing: there is still a
    // graph to run.
    CHECK(small.compute_bytes(0) > 0);
}

TEST(the_total_is_the_weights_plus_the_cache_plus_the_compute) {
    ModelShape shape;
    shape.known        = true;
    shape.weights      = 8ULL * 1024 * 1024 * 1024;
    shape.layers       = 32;
    shape.vocab        = 32000;
    shape.kv_per_token = 2048;

    CHECK_EQ(shape.resident_bytes(4096), shape.weights + shape.kv_bytes(4096));
    CHECK_EQ(shape.total_bytes(4096, 512),
             shape.resident_bytes(4096) + shape.compute_bytes(512));
    // The split divides what follows the layers; the compute buffers do not.
    CHECK(shape.total_bytes(4096, 512) > shape.resident_bytes(4096));
}

TEST(a_file_that_is_not_a_gguf_reports_its_size_and_nothing_else) {
    TempDir dir;
    const std::filesystem::path file = dir.path() / "not-a-model.gguf";
    { std::ofstream out(file); out << "this is not a model"; }

    const ModelShape shape = read_model_shape(file);
    CHECK(!shape.known);
    CHECK(shape.weights > 0);   // the caller can still fall back on the size
    CHECK_EQ(shape.kv_per_token, std::uint64_t{0});
}

TEST(a_missing_file_has_no_shape_at_all) {
    TempDir dir;
    const ModelShape shape = read_model_shape(dir.path() / "gone.gguf");
    CHECK(!shape.known);
    CHECK_EQ(shape.weights, std::uint64_t{0});
}

TEST(a_gguf_header_is_read_for_its_attention_shape) {
    TempDir dir;
    const std::filesystem::path file = dir.path() / "plain.gguf";
    write_test_gguf(file, /*layers=*/32, /*embd=*/4096, /*heads=*/32,
                    /*kv_heads=*/{8}, /*key_len=*/128, /*vocab=*/32000);

    const ModelShape shape = read_model_shape(file);
    CHECK(shape.known);
    CHECK_EQ(shape.layers, std::uint32_t{32});
    CHECK_EQ(shape.vocab, std::uint32_t{32000});
    // 32 layers x 8 KV heads x (128 + 128) x 2 bytes.
    CHECK_EQ(shape.kv_per_token, std::uint64_t{32} * 8 * 256 * 2);
}

TEST(a_hybrid_model_is_not_charged_for_the_layers_that_keep_no_cache) {
    // LFM2 and friends write head_count_kv as one value per layer, with a zero
    // for every layer that has no KV cache. Reading only the first value would
    // over-count such a model several times over -- and reading the scalar
    // form of the key would abort, since it is an array.
    TempDir dir;
    const std::filesystem::path file = dir.path() / "hybrid.gguf";
    write_test_gguf(file, /*layers=*/4, /*embd=*/2048, /*heads=*/32,
                    /*kv_heads=*/{0, 0, 8, 0}, /*key_len=*/64, /*vocab=*/65536);

    const ModelShape shape = read_model_shape(file);
    CHECK(shape.known);
    CHECK_EQ(shape.layers, std::uint32_t{4});
    // Only the third layer costs anything: 8 heads x (64 + 64) x 2 bytes.
    CHECK_EQ(shape.kv_per_token, std::uint64_t{8} * 128 * 2);
}

TEST(a_tensor_table_says_which_blocks_actually_cache) {
    TempDir dir;
    const std::filesystem::path file = dir.path() / "hybrid-tensors.gguf";
    // 12 blocks, every fourth one attending -- the shape of a qwen3next, whose
    // header states one KV head count for all 48 blocks when only 12 have a
    // cache at all. Reading the tensors is what tells them apart.
    write_test_gguf_with_tensors(file, /*layers=*/12, /*attention_every=*/4,
                                 /*embd=*/64, /*kv_width=*/16, /*vocab=*/128);

    const ModelShape shape = read_model_shape(file);
    CHECK(shape.known);
    CHECK_EQ(shape.layers, std::uint32_t{12});
    // 12 blocks plus the output.
    CHECK_EQ(shape.units.size(), std::size_t{13});

    int caching = 0;
    for (std::size_t i = 0; i < 12; ++i) {
        if (shape.units[i].kv_per_token > 0) {
            ++caching;
            // K and V are 16 wide each, two bytes an element.
            CHECK_EQ(shape.units[i].kv_per_token, std::uint64_t{(16 + 16) * 2});
            CHECK_EQ(shape.units[i].state, std::uint64_t{0});
        } else {
            CHECK(shape.units[i].state > 0);  // recurrent instead
        }
    }
    CHECK_EQ(caching, 3);
    CHECK_EQ(shape.kv_per_token, std::uint64_t{3 * (16 + 16) * 2});
    // The output unit holds output.weight, and caches nothing.
    CHECK(shape.units.back().weights > 0);
    CHECK_EQ(shape.units.back().kv_per_token, std::uint64_t{0});
}

TEST(the_input_embedding_is_not_charged_to_a_card) {
    TempDir dir;
    const std::filesystem::path file = dir.path() / "embedding.gguf";
    write_test_gguf_with_tensors(file, /*layers=*/4, /*attention_every=*/1,
                                 /*embd=*/64, /*kv_width=*/16, /*vocab=*/1024);

    const ModelShape shape = read_model_shape(file);
    // llama.cpp keeps the input layer in system memory whatever the offload
    // settings say, so counting it against video memory refuses models that fit.
    CHECK_EQ(shape.host_weights, std::uint64_t{64} * 1024 * sizeof(float));

    // And it is not also counted among the units, which is what a card is
    // asked to divide. The output projection is the same size and *is* placed,
    // so the two are only distinguishable by name.
    std::uint64_t placed = 0;
    for (const ModelUnit& unit : shape.units) {
        placed += unit.weights;
    }
    CHECK_EQ(shape.units.back().weights,
             shape.host_weights + std::uint64_t{64} * sizeof(float));  // output + its norm
    CHECK(placed > shape.host_weights);
}

TEST(a_header_without_a_tensor_table_still_reports_its_cache) {
    // The metadata-only fixture: nothing to place layer by layer, so `units`
    // stays empty and the split falls back to dividing proportionally -- but
    // the cache is still worth knowing, and the header alone gives it.
    TempDir dir;
    const std::filesystem::path file = dir.path() / "bare.gguf";
    write_test_gguf(file, /*layers=*/4, /*embd=*/64, /*heads=*/4,
                    /*kv_heads=*/{2}, /*key_len=*/16, /*vocab=*/128);

    const ModelShape shape = read_model_shape(file);
    CHECK(shape.known);
    CHECK(shape.units.empty());
    CHECK_EQ(shape.kv_per_token, std::uint64_t{4} * 2 * (16 + 16) * 2);
}

namespace {

/// A GGUF of `layers` blocks that all attend, with a sliding window of
/// `window` in its header and, unless `pattern` is empty, the flag per block
/// that says which ones use it -- the way flint writes them.
void write_sliding_gguf(const std::filesystem::path& file, const std::string& arch, std::uint32_t layers,
                        std::uint32_t window, const std::vector<bool>& pattern,
                        const std::function<void(gguf_context*)>& more = nullptr) {
    ggml_init_params init{};
    init.mem_size   = static_cast<std::size_t>(layers + 8) * 4 * ggml_tensor_overhead();
    init.mem_buffer = nullptr;
    init.no_alloc   = true;  // shapes only
    ggml_context* ctx = ggml_init(init);

    gguf_context* gguf = gguf_init_empty();
    gguf_set_val_str(gguf, "general.architecture", arch.c_str());
    gguf_set_val_u32(gguf, (arch + ".block_count").c_str(), layers);
    gguf_set_val_u32(gguf, (arch + ".embedding_length").c_str(), 64);
    gguf_set_val_u32(gguf, (arch + ".attention.sliding_window").c_str(), window);
    if (more) {
        more(gguf);
    }
    if (!pattern.empty()) {
        std::vector<std::int8_t> flags;
        for (const bool slides : pattern) {
            flags.push_back(slides ? 1 : 0);
        }
        gguf_set_arr_data(gguf, (arch + ".attention.sliding_window_pattern").c_str(), GGUF_TYPE_BOOL,
                          flags.data(), flags.size());
    }

    const auto add = [&](const std::string& name, std::int64_t rows, std::int64_t columns) {
        ggml_tensor* tensor = ggml_new_tensor_2d(ctx, GGML_TYPE_F32, rows, columns);
        ggml_set_name(tensor, name.c_str());
        gguf_add_tensor(gguf, tensor);
    };
    add("token_embd.weight", 64, 128);
    add("output.weight", 64, 128);
    for (std::uint32_t layer = 0; layer < layers; ++layer) {
        const std::string prefix = "blk." + std::to_string(layer) + ".";
        add(prefix + "attn_q.weight", 64, 64);
        add(prefix + "attn_k.weight", 64, 16);
        add(prefix + "attn_v.weight", 64, 16);
    }

    gguf_write_to_file(gguf, file.string().c_str(), /*only_meta=*/true);
    gguf_free(gguf);
    ggml_free(ctx);
}

}  // namespace

TEST(crucibles_own_gguf_reader_reads_what_ggml_wrote) {
    // A model is read without llama.cpp: whichever runtime is in use, or none.
    TempDir dir;
    const std::filesystem::path file = dir.path() / "read.gguf";
    {
        ggml_init_params init{};
        init.mem_size   = 16 * ggml_tensor_overhead() + 4 * 64 * 64 * sizeof(float);
        init.mem_buffer = nullptr;
        init.no_alloc   = false;
        ggml_context* ctx  = ggml_init(init);
        gguf_context* gguf = gguf_init_empty();
        gguf_set_val_str(gguf, "general.architecture", "testarch");
        gguf_set_val_u32(gguf, "testarch.block_count", 2);
        gguf_set_val_i32(gguf, "testarch.negative", -5);
        gguf_set_val_f32(gguf, "testarch.rope", 0.5F);
        const std::int32_t heads[] = {4, 0, 4};
        gguf_set_arr_data(gguf, "testarch.attention.head_count_kv", GGUF_TYPE_INT32, heads, 3);
        const char* tokens[] = {"a", "bc", "def"};
        gguf_set_arr_str(gguf, "tokenizer.ggml.tokens", tokens, 3);
        for (const char* name : {"token_embd.weight", "blk.0.attn_q.weight", "blk.1.attn_q.weight"}) {
            ggml_tensor* tensor = ggml_new_tensor_2d(ctx, GGML_TYPE_F32, 64, 16);
            ggml_set_name(tensor, name);
            gguf_add_tensor(gguf, tensor);
        }
        gguf_write_to_file(gguf, file.string().c_str(), /*only_meta=*/false);
        gguf_free(gguf);
        ggml_free(ctx);
    }
    std::string error;
    const std::optional<gguf::File> read = gguf::File::read(file, &error);
    CHECK(read.has_value());
    CHECK(error.empty());
    if (!read) {
        return;
    }
    CHECK_EQ(read->text("general.architecture"), std::string("testarch"));
    CHECK(read->unsigneds("testarch.block_count") == std::vector<std::uint64_t>({2}));
    CHECK(read->unsigneds("testarch.negative") == std::vector<std::uint64_t>({0}));
    CHECK(read->unsigneds("testarch.attention.head_count_kv") == std::vector<std::uint64_t>({4, 0, 4}));
    CHECK(read->unsigneds("testarch.rope").empty());
    CHECK_EQ(read->length("tokenizer.ggml.tokens"), std::uint64_t{3});
    CHECK(read->text("missing").empty());
    CHECK_EQ(read->tensors().size(), std::size_t{3});
    CHECK_EQ(read->tensors()[1].name, std::string("blk.0.attn_q.weight"));
    CHECK(read->tensors()[1].ne == std::vector<std::int64_t>({64, 16}));
    for (const gguf::Tensor& tensor : read->tensors()) {
        CHECK_EQ(tensor.size, std::uint64_t{64 * 16 * sizeof(float)});
    }

    // Not a GGUF, and one cut short, are nothing, and say why.
    const std::filesystem::path text = dir.path() / "not.gguf";
    std::ofstream(text) << "hello";
    CHECK(!gguf::File::read(text, &error).has_value());
    CHECK(error.find("not a GGUF") != std::string::npos);
    const std::filesystem::path cut = dir.path() / "cut.gguf";
    std::filesystem::copy_file(file, cut);
    std::filesystem::resize_file(cut, 40);
    CHECK(!gguf::File::read(cut, &error).has_value());
}

TEST(a_window_cache_charges_a_sliding_layer_its_window_and_a_batch) {
    // flint's shape in miniature: three of four layers slide, 513 back.
    ModelShape shape;
    shape.known                = true;
    shape.window               = 513;
    shape.kv_per_token         = 4 * 2048;
    shape.sliding_kv_per_token = 3 * 2048;

    // llama.cpp's own sizing: the window and a batch past it, padded to 256.
    CHECK_EQ(shape.sliding_cells(32768, 512, true), std::uint64_t{1280});
    // Off, nothing changes: the whole context on every layer.
    CHECK_EQ(shape.sliding_cells(32768, 512, false), std::uint64_t{0});
    CHECK_EQ(shape.kv_bytes(32768, 0), std::uint64_t{4} * 2048 * 32768);
    CHECK_EQ(shape.kv_bytes(32768, 1280), std::uint64_t{2048} * 32768 + std::uint64_t{3} * 2048 * 1280);
    // A smaller batch leaves less slack past the window.
    CHECK_EQ(shape.sliding_cells(32768, 128, true), std::uint64_t{768});
    // And a context the window already covers saves nothing.
    CHECK_EQ(shape.sliding_cells(1024, 512, true), std::uint64_t{1024});
    CHECK_EQ(shape.kv_bytes(1024, shape.sliding_cells(1024, 512, true)), shape.kv_bytes(1024));
    // Every sequence of the context keeps a window of its own: seventeen of
    // gpt-oss's 128 and a batch, padded, in a delegator's 4096.
    ModelShape oss;
    oss.window = 128;
    CHECK_EQ(oss.sliding_cells(4096, 512, true, 17), std::uint64_t{2816});
    CHECK_EQ(oss.sliding_cells(2048, 512, true, 17), std::uint64_t{2048});

    // A model without a window has no sliding cells to speak of.
    ModelShape plain;
    plain.known        = true;
    plain.kv_per_token = 2048;
    CHECK_EQ(plain.sliding_cells(32768, 512, true), std::uint64_t{0});
}

TEST(a_looped_models_passes_are_layers_that_carry_only_a_cache) {
    // Inkling 2 Mini's shape in miniature: blocks 1 and 2 of four run three
    // times, and llama.cpp lays the second and third passes out after the
    // four blocks, as layers of their own.
    TempDir dir;
    const std::filesystem::path file = dir.path() / "looped.gguf";
    write_sliding_gguf(file, "loopy", 4, 0, {}, [](gguf_context* gguf) {
        gguf_set_val_u32(gguf, "loopy.loop.count", 3);
        gguf_set_val_u32(gguf, "loopy.loop.start", 1);
        gguf_set_val_u32(gguf, "loopy.loop.end", 3);
    });
    const ModelShape shape = read_model_shape(file);
    CHECK(shape.known);
    CHECK_EQ(shape.layers, std::uint32_t{8});
    CHECK_EQ(shape.units.size(), std::size_t{9});
    if (shape.units.size() != 9) {
        return;
    }
    // Each pass caches what its block caches, and weighs nothing: the weights
    // are the block's, and stay with it.
    for (std::size_t slot = 4; slot < 8; ++slot) {
        CHECK_EQ(shape.units[slot].weights, std::uint64_t{0});
        CHECK_EQ(shape.units[slot].kv_per_token, shape.units[1].kv_per_token);
    }
    CHECK(shape.units[1].weights > 0);
    CHECK_EQ(shape.kv_per_token, std::uint64_t{8} * shape.units[0].kv_per_token);

    // And one that is not looped is the blocks it has.
    const std::filesystem::path plain = dir.path() / "plain.gguf";
    write_sliding_gguf(plain, "plainarch", 4, 0, {});
    CHECK_EQ(read_model_shape(plain).layers, std::uint32_t{4});
    CHECK(shape.looped);
    CHECK(!read_model_shape(plain).looped);

    // And it asks for flash attention outright, where llama.cpp's "auto"
    // would read a pass on another card from its block's weights as a card
    // that cannot do it, and turn it off. A plain model keeps "auto".
    ModelParams looped_seat;
    looped_seat.path       = file.string();
    looped_seat.flash_attn = true;
    CHECK(flash_attention_outright(looped_seat));
    ModelParams plain_seat = looped_seat;
    plain_seat.path = plain.string();
    CHECK(!flash_attention_outright(plain_seat));
    looped_seat.flash_attn = false;
    CHECK(!flash_attention_outright(looped_seat));
}

TEST(the_header_says_which_layers_slide) {
    TempDir dir;
    const std::filesystem::path file = dir.path() / "flint-like.gguf";
    write_sliding_gguf(file, "testarch", 4, 128, {true, true, false, true});

    const ModelShape shape = read_model_shape(file);
    CHECK(shape.known);
    CHECK_EQ(shape.window, std::uint32_t{128});
    CHECK_EQ(shape.units.size(), std::size_t{5});
    if (shape.units.size() != 5) {
        return;
    }
    CHECK(shape.units[0].sliding);
    CHECK(shape.units[1].sliding);
    CHECK(!shape.units[2].sliding);
    CHECK(shape.units[3].sliding);
    CHECK(!shape.units[4].sliding);   // the output caches nothing
    // K and V 16 wide each, two bytes an element, on the three that slide.
    CHECK_EQ(shape.sliding_kv_per_token, std::uint64_t{3 * (16 + 16) * 2});

    // A sliding layer is charged its window with the window cache, and the
    // whole context without; a layer that does not slide always the whole.
    const std::uint64_t cells = shape.sliding_cells(8192, 512, true);
    CHECK_EQ(shape.unit_bytes(0, 8192, cells), shape.units[0].weights + std::uint64_t{(16 + 16) * 2} * cells);
    CHECK_EQ(shape.unit_bytes(0, 8192), shape.units[0].weights + std::uint64_t{(16 + 16) * 2} * 8192);
    CHECK_EQ(shape.unit_bytes(2, 8192, cells), shape.unit_bytes(2, 8192));
}

TEST(gpt_oss_slides_on_every_other_layer_without_saying_so) {
    // Its files state the window and leave which layers use it to llama.cpp,
    // whose default for the architecture is every other one, from the first.
    TempDir dir;
    const std::filesystem::path file = dir.path() / "gpt-oss-like.gguf";
    write_sliding_gguf(file, "gpt-oss", 4, 128, {});

    const ModelShape shape = read_model_shape(file);
    CHECK_EQ(shape.units.size(), std::size_t{5});
    if (shape.units.size() != 5) {
        return;
    }
    CHECK(shape.units[0].sliding);
    CHECK(!shape.units[1].sliding);
    CHECK(shape.units[2].sliding);
    CHECK(!shape.units[3].sliding);
}

TEST(a_window_on_an_unknown_pattern_is_charged_the_whole_cache) {
    // A window, and nothing to say which layers use it: charging all of them
    // the whole context is wrong by too much, which is the safe way round.
    TempDir dir;
    const std::filesystem::path file = dir.path() / "unknown.gguf";
    write_sliding_gguf(file, "testarch", 4, 128, {});

    const ModelShape shape = read_model_shape(file);
    CHECK_EQ(shape.window, std::uint32_t{128});
    CHECK_EQ(shape.sliding_kv_per_token, std::uint64_t{0});
    CHECK_EQ(shape.kv_bytes(8192, shape.sliding_cells(8192, 512, true)), shape.kv_bytes(8192));
}

TEST(a_stated_head_dimension_beats_dividing_the_embedding_by_the_heads) {
    // qwen3next states a key length of 256 against an embedding of 2048 over
    // 16 heads, which would derive as 128 -- half the real cache.
    TempDir dir;
    const std::filesystem::path file = dir.path() / "stated.gguf";
    write_test_gguf(file, /*layers=*/48, /*embd=*/2048, /*heads=*/16,
                    /*kv_heads=*/{2}, /*key_len=*/256, /*vocab=*/151936);

    const ModelShape shape = read_model_shape(file);
    CHECK(shape.known);
    CHECK_EQ(shape.kv_per_token, std::uint64_t{48} * 2 * 512 * 2);
}

TEST(the_header_says_what_context_the_model_was_trained_to) {
    // As far as a context grown to fit the cards may go: gpt-oss says 131072.
    TempDir dir;
    const std::filesystem::path file = dir.path() / "trained.gguf";
    gguf_context* gguf = gguf_init_empty();
    gguf_set_val_str(gguf, "general.architecture", "testarch");
    gguf_set_val_u32(gguf, "testarch.block_count", 4);
    gguf_set_val_u32(gguf, "testarch.context_length", 131072);
    gguf_write_to_file(gguf, file.string().c_str(), /*only_meta=*/true);
    gguf_free(gguf);
    CHECK_EQ(read_model_shape(file).trained, std::uint32_t{131072});

    // A file that does not say is read as not saying.
    const std::filesystem::path silent = dir.path() / "silent.gguf";
    write_test_gguf(silent, /*layers=*/4, /*embd=*/64, /*heads=*/4, /*kv_heads=*/{4}, /*key_len=*/16,
                    /*vocab=*/128);
    CHECK_EQ(read_model_shape(silent).trained, std::uint32_t{0});
}

// ---------------------------------------------------------------------------
// Resource monitor
// ---------------------------------------------------------------------------

TEST(a_gpu_line_becomes_a_reading) {
    util::ResourceSample sample;
    CHECK(util::parse_gpu_line("NVIDIA GeForce RTX 4070, 2749, 12282, 55, 47", sample));
    CHECK_EQ(sample.name, "NVIDIA GeForce RTX 4070");
    CHECK_EQ(sample.used,  std::uint64_t{2749} * 1024 * 1024);
    CHECK_EQ(sample.total, std::uint64_t{12282} * 1024 * 1024);
    CHECK_EQ(sample.temperature_c, 55);
    CHECK_EQ(sample.busy_percent, 47);
    CHECK_EQ(sample.memory_percent(), 22);
}

TEST(a_card_that_reports_no_sensor_is_not_a_parse_failure) {
    // Plenty of cards report no temperature, and some report no utilization.
    // That is a fact about the card, and the memory figures are still wanted.
    util::ResourceSample sample;
    CHECK(util::parse_gpu_line("Quadro K600, 100, 1024, [N/A], [N/A]", sample));
    CHECK_EQ(sample.temperature_c, -1);
    CHECK_EQ(sample.busy_percent, -1);
    CHECK_EQ(sample.memory_percent(), 10);

    // But a line with no memory in it is not a reading at all.
    CHECK(!util::parse_gpu_line("something went wrong", sample));
    CHECK(!util::parse_gpu_line("", sample));
}

TEST(memory_is_measured_as_available_not_free) {
    // The distinction that matters on a machine running Crucible: after reading a
    // 30 GB model, nearly all of "free" memory is page cache. Reporting 98%
    // used would be true of nothing anybody cares about.
    const std::string meminfo =
        "MemTotal:       49000000 kB\n"
        "MemFree:          800000 kB\n"
        "MemAvailable:   40000000 kB\n"
        "Buffers:          100000 kB\n";
    std::uint64_t used  = 0;
    std::uint64_t total = 0;
    CHECK(util::parse_meminfo(meminfo, used, total));
    CHECK_EQ(total, std::uint64_t{49000000} * 1024);
    CHECK_EQ(used,  std::uint64_t{9000000} * 1024);

    CHECK(!util::parse_meminfo("nothing useful here\n", used, total));
}

TEST(macos_page_counts_become_bytes_used) {
    // Trimmed from real vm_stat output. The trailing full stop is part of the
    // format, and the page size is 16 KiB on Apple silicon rather than 4.
    const std::string vm_stat =
        "Mach Virtual Memory Statistics: (page size of 16384 bytes)\n"
        "Pages free:                       100.\n"
        "Pages active:                     500.\n"
        "Pages inactive:                   200.\n"
        "Pages speculative:                 50.\n"
        "Pages wired down:                 150.\n"
        "Pages purgeable:                   25.\n";

    const std::uint64_t page  = 16384;
    const std::uint64_t total = std::uint64_t{1000} * page;
    std::uint64_t used = 0;
    CHECK(util::parse_vm_stat(vm_stat, page, total, used));

    // An older vm_stat, with no anonymous pages: free, speculative and
    // purgeable are what can go, 175 of the 1000 pages.
    CHECK_EQ(used, std::uint64_t{825} * page);

    // Today's: what Activity Monitor calls Memory Used, the programs' own
    // pages less the purgeable ones, wired and compressed. 275 + 150 + 30 of
    // the 1000. The 400 pages of cached files are not in it: counted, a Mac
    // up a while had next to nothing available and let models go that fit.
    const std::string current = vm_stat
        + "File-backed pages:                400.\n"
          "Anonymous pages:                  300.\n"
          "Pages stored in compressor:        90.\n"
          "Pages occupied by compressor:      30.\n";
    CHECK(util::parse_vm_stat(current, page, total, used));
    CHECK_EQ(used, std::uint64_t{455} * page);

    // Nothing recognizable is not a reading, however long the text is.
    CHECK(!util::parse_vm_stat("no pages here\n", page, total, used));
    CHECK(!util::parse_vm_stat(vm_stat, page, /*total=*/0, used));
}

TEST(processor_time_is_split_into_busy_and_total) {
    // Fields: user nice system idle iowait irq softirq steal. Idle and iowait
    // are the two that are not work.
    std::uint64_t busy  = 0;
    std::uint64_t total = 0;
    CHECK(util::parse_stat("cpu  100 20 30 700 50 0 0 0\ncpu0 1 2 3 4\n", busy, total));
    CHECK_EQ(total, std::uint64_t{900});
    CHECK_EQ(busy,  std::uint64_t{150});

    // The per-core lines are not the aggregate, and must not be read as one.
    CHECK(!util::parse_stat("cpu0 1 2 3 4\n", busy, total));
}

TEST(a_processor_name_is_a_name_not_a_legal_notice) {
    CHECK_EQ(util::parse_cpu_name("model name\t: 12th Gen Intel(R) Core(TM) i5-12400\n"),
             "12th Gen Intel Core i5-12400");
    CHECK_EQ(util::parse_cpu_name("model name : AMD Ryzen 9 7950X 16-Core Processor\n"),
             "AMD Ryzen 9 7950X 16-Core");
    // The clock is not part of the name, and on a modern part it is not the
    // clock either.
    CHECK_EQ(util::parse_cpu_name("model name : Intel(R) Xeon(R) CPU E5-2670 @ 2.60GHz\n"),
             "Intel Xeon E5-2670");
    CHECK(util::parse_cpu_name("flags : fpu vme\n").empty());
}


TEST(backends_from_before_a_folder_each_move_into_their_llama_cpps) {
    // An install from before each llama.cpp had its own folder: the modules,
    // their manifest and NVIDIA's libraries loose in runtimes/. The first look
    // moves them where this runtime reads them, rather than downloading them
    // all again.
    TempDir              temp;
    const ScopedDataHome home(temp.path());
    const std::filesystem::path runtimes = paths::runtimes_dir();
    std::filesystem::create_directories(runtimes / "cuda");
    const std::string module = std::string("libggml-cpu-test") + std::string(crucible::module_suffix());
    std::ofstream(runtimes / module) << "x";
    std::ofstream(runtimes / "cuda" / "libcublas.so.12") << "x";
    std::ofstream(runtimes / "manifest.json")
        << R"({"cpu": {"llama_tag": ")" << CRUCIBLE_LLAMA_TAG << R"(", "source": "downloaded"}})";

    (void)RuntimeRegistry::scan();

    CHECK(std::filesystem::exists(paths::backends_dir() / module));
    CHECK(std::filesystem::exists(paths::backends_dir() / "manifest.json"));
    // NVIDIA's libraries stay where every llama.cpp's CUDA module finds them.
    CHECK(std::filesystem::exists(runtimes / "cuda" / "libcublas.so.12"));
    CHECK(!std::filesystem::exists(runtimes / module));
    CHECK(!std::filesystem::exists(runtimes / "manifest.json"));
}

// ---------------------------------------------------------------------------
// Which llama.cpp: runtimes of this Crucible built with others
// ---------------------------------------------------------------------------


namespace {

/// A release list with this Crucible's runtime published for each of `tags`.
std::string releases_offering(const std::vector<std::pair<std::string, std::string>>& tags) {
    nlohmann::json assets = nlohmann::json::array();
    for (const auto& [tag, url] : tags) {
        assets.push_back({{"name", llama_versions::core_asset(tag)}, {"browser_download_url", url}, {"size", 2048}});
    }
    return nlohmann::json::array({{{"tag_name", "llama-b99999"}, {"draft", false}, {"assets", assets}}}).dump();
}

}  // namespace

TEST(llama_cpp_versions_are_listed_newest_first_with_what_is_running) {
    TempDir              temp;
    const ScopedDataHome home(temp.path());
    CHECK(llama_versions::is_tag("b12701"));
    CHECK(!llama_versions::is_tag("v1.5.0"));
    CHECK(!llama_versions::is_tag("b12/../x"));
    CHECK_EQ(llama_versions::tag_number("b13000"), 13000LL);
    CHECK(llama_versions::core_asset("b13000").find(std::string("-") + CRUCIBLE_VERSION + "-b13000.tar.gz")
          != std::string::npos);

    const std::vector<llama_versions::Version> listed =
        llama_versions::list(releases_offering({{"b99998", "https://x/a"}, {"b1", "https://x/b"}}));
    CHECK(listed.size() >= 3);
    CHECK_EQ(listed.front().tag, std::string("b99998"));
    CHECK(!listed.front().installed);
    CHECK_EQ(listed.front().url, std::string("https://x/a"));
    const auto running = std::find_if(listed.begin(), listed.end(),
                                      [](const auto& v) { return v.tag == CRUCIBLE_LLAMA_TAG; });
    CHECK(running != listed.end());
    CHECK(running != listed.end() && running->running && running->installed && running->chosen);
}

TEST(a_newer_llama_cpp_is_installed_chosen_and_kept_apart) {
    TempDir              temp;
    const ScopedDataHome home(temp.path());
    // A runtime package as the release would publish it, served from disk.
    const std::filesystem::path pack = temp.path() / "pack";
    std::filesystem::create_directories(pack);
    std::ofstream(pack / "runtime.json") << R"({"crucible": ")" << CRUCIBLE_VERSION << R"(", "llama_tag": "b99998"})";
    std::ofstream(pack / "libcrucible-program.so") << "x";
    const std::filesystem::path archive = temp.path() / "core.tar.gz";
    util::Subprocess tar;
    std::string      error;
    CHECK(tar.start({"tar", "-czf", archive.string(), "-C", pack.string(), "."}, {}, {}, error));
    std::string line;
    while (tar.read_line(line)) {
    }
    CHECK_EQ(tar.wait(), 0);
    const std::string offered = releases_offering({{"b99998", "file://" + archive.generic_string()}});

    std::vector<std::string> said;
    CHECK(llama_versions::install("b99998", offered, error, [&said](std::string s) { said.push_back(std::move(s)); }));
    CHECK(error.empty());
    CHECK(std::filesystem::exists(llama_versions::core_dir("b99998") / "runtime.json"));
    CHECK(!said.empty() && said.front().find("downloading " + llama_versions::core_asset("b99998")) == 0);

    // Chosen, it is what the next start loads; it cannot then be deleted.
    CHECK(llama_versions::choose("b99998", error));
    CHECK_EQ(llama_versions::chosen_tag(), std::string("b99998"));
    CHECK(!llama_versions::remove("b99998", error));
    // Nor the running one; and one that is not installed cannot be chosen.
    CHECK(!llama_versions::remove(CRUCIBLE_LLAMA_TAG, error));
    CHECK(!llama_versions::choose("b99997", error));
    // Back to the one the installer brought, and then it goes.
    CHECK(llama_versions::choose("", error));
    CHECK(llama_versions::chosen_tag().empty());
    CHECK(llama_versions::remove("b99998", error));
    CHECK(!std::filesystem::exists(llama_versions::core_dir("b99998")));

    // A package that says it is another Crucible's, or another llama.cpp's,
    // is not put in place.
    std::ofstream(pack / "runtime.json") << R"({"crucible": "0.0.1", "llama_tag": "b99998"})";
    std::filesystem::remove(archive);
    util::Subprocess again;
    CHECK(again.start({"tar", "-czf", archive.string(), "-C", pack.string(), "."}, {}, {}, error));
    while (again.read_line(line)) {
    }
    CHECK_EQ(again.wait(), 0);
    CHECK(!llama_versions::install("b99998", offered, error));
    CHECK(!std::filesystem::exists(llama_versions::core_dir("b99998")));
}

TEST(a_llama_cpp_chosen_under_another_crucible_is_not_chosen_here) {
    TempDir              temp;
    const ScopedDataHome home(temp.path());
    // What an older Crucible chose: its runtime is in core/<its version>/,
    // and this one has none for it. The launcher loads the bundled one.
    std::filesystem::create_directories(paths::runtimes_dir() / "core" / "0.0.1" / "b99998");
    std::ofstream(paths::runtimes_dir() / "core" / "0.0.1" / "b99998" / "runtime.json") << "{}";
    std::ofstream(paths::runtimes_dir() / "active") << "b99998\n";
    CHECK(llama_versions::chosen_tag().empty());
    const auto listed  = llama_versions::list("[]");
    const auto chosen  = std::count_if(listed.begin(), listed.end(), [](const auto& v) { return v.chosen; });
    const auto running = std::find_if(listed.begin(), listed.end(), [](const auto& v) { return v.running; });
    CHECK_EQ(chosen, std::ptrdiff_t{1});
    CHECK(running != listed.end() && running->chosen);
}

// ---------------------------------------------------------------------------
// MLX's packages as a runtime
// ---------------------------------------------------------------------------


TEST(mlxs_versions_are_read_off_its_packages_records) {
    CHECK_EQ(lab::mlx::version_in("mlx-0.29.1.dist-info", "mlx"), std::string("0.29.1"));
    CHECK_EQ(lab::mlx::version_in("mlx_lm-0.28.0.dist-info", "mlx-lm"), std::string("0.28.0"));
    // Another package whose name starts the same is not this one.
    CHECK(lab::mlx::version_in("mlx_lm-0.28.0.dist-info", "mlx").empty());
    CHECK(lab::mlx::version_in("mlx_metal-0.29.1.dist-info", "mlx").empty());
    CHECK(lab::mlx::version_in("mlx-0.29.1", "mlx").empty());

    TempDir              temp;
    const ScopedDataHome home(temp.path());
    CHECK(!lab::mlx::versions().present);
#if defined(_WIN32)
    const std::filesystem::path site = lab::pyenv::venv_dir() / "Lib" / "site-packages";
#else
    const std::filesystem::path site = lab::pyenv::venv_dir() / "lib" / "python3.14" / "site-packages";
#endif
    std::filesystem::create_directories(site / "mlx-0.29.1.dist-info");
    std::filesystem::create_directories(site / "mlx_lm-0.28.0.dist-info");
    std::filesystem::create_directories(site / "mlx_metal-0.29.1.dist-info");
    const lab::mlx::Versions found = lab::mlx::versions();
    CHECK(found.present);
    CHECK_EQ(found.mlx, std::string("0.29.1"));
    CHECK_EQ(found.mlx_lm, std::string("0.28.0"));
    // Before a check, what is newest reads as what is here: nothing to update.
    CHECK_EQ(found.newest_mlx_lm, std::string("0.28.0"));
    CHECK(!lab::mlx::update_available());
}

TEST(what_pip_would_install_is_read_from_its_report) {
    std::string mlx;
    std::string mlx_lm;
    CHECK(lab::mlx::read_report(R"({"version": "1", "install": [
        {"metadata": {"name": "mlx-lm", "version": "0.28.2"}},
        {"metadata": {"name": "transformers", "version": "4.57.0"}},
        {"metadata": {"name": "MLX", "version": "0.29.3"}}]})", mlx, mlx_lm));
    CHECK_EQ(mlx, std::string("0.29.3"));
    CHECK_EQ(mlx_lm, std::string("0.28.2"));
    // Nothing to install is nothing newer.
    std::string none_mlx;
    std::string none_lm;
    CHECK(lab::mlx::read_report(R"({"version": "1", "install": []})", none_mlx, none_lm));
    CHECK(none_mlx.empty() && none_lm.empty());
    CHECK(!lab::mlx::read_report("pip says no", none_mlx, none_lm));
    // A warning in the same stream as the report is passed over.
    std::string warned;
    CHECK(lab::mlx::read_report("WARNING: a cache is not writable\n"
                                R"({"install": [{"metadata": {"name": "mlx", "version": "0.30.0"}}]})",
                                warned, none_lm));
    CHECK_EQ(warned, std::string("0.30.0"));
}

TEST(a_llama_cpp_without_a_backend_in_use_says_so_and_is_not_chosen_on_its_own) {
    TempDir              temp;
    const ScopedDataHome home(temp.path());
    // The processor's backend in use now, and a newer llama.cpp with none.
    const std::string cpu = std::string(crucible::module_prefix()) + "cpu-x64" + std::string(crucible::module_suffix());
    std::filesystem::create_directories(paths::backends_dir());
    std::ofstream(paths::backends_dir() / cpu) << "x";
    std::filesystem::create_directories(llama_versions::core_dir("b99998"));
    std::ofstream(llama_versions::core_dir("b99998") / "runtime.json") << "{}";
    const auto lacking = [] {
        for (const llama_versions::Version& v : llama_versions::list("[]")) {
            if (v.tag == "b99998") {
                return v.lacking;
            }
        }
        return std::vector<std::string>{"not listed"};
    };
    CHECK_EQ(lacking().size(), std::size_t{1});
    CHECK(!lacking().empty() && lacking().front() == std::string(backend_info(BackendKind::Cpu).name));
    // With its own, nothing is lacking.
    std::filesystem::create_directories(paths::runtimes_dir() / "backends" / "b99998");
    std::ofstream(paths::runtimes_dir() / "backends" / "b99998" / cpu) << "x";
    CHECK(lacking().empty());
}

// Only glibc keeps what is freed, and a sanitizer's allocator is not glibc's.
#if defined(__GLIBC__) && !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
namespace {

/// What this process holds that is not a file's, in MiB.
long held_mib() {
    std::ifstream in("/proc/self/status");
    std::string   line;
    while (std::getline(in, line)) {
        if (line.rfind("RssAnon:", 0) == 0) {
            return std::stol(line.substr(8)) / 1024;
        }
    }
    return 0;
}

}  // namespace

TEST(memory_that_was_freed_goes_back_to_the_system) {
    // What a model's header and its words leave behind them: a hundred
    // megabytes in small pieces, with one still in use after them all, so
    // there is no end for the C library to cut off by itself.
    std::vector<std::string> pieces;
    pieces.reserve(1600);
    for (int i = 0; i < 1600; ++i) {
        pieces.emplace_back(std::size_t{64} << 10U, 'x');
    }
    const std::string last(std::size_t{100} << 10U, 'x');
    const long        full = held_mib();
    pieces.clear();
    util::give_back_memory();
    CHECK(full - held_mib() > 80);
    CHECK_EQ(last.size(), std::size_t{100} << 10U);
}
#endif
