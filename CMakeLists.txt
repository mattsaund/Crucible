cmake_minimum_required(VERSION 3.24)
project(crucible
    VERSION     1.7.1
    DESCRIPTION "An all in one local AI workshop: build software and chat with experts, and get, make and measure local models"
    LANGUAGES   C CXX)

# A pre-release says so after the numbers ("-pre.1"). Crucible's update check
# ranks it below the release with the same numbers, and the installers
# workflow makes a tag with a dash a GitHub pre-release. Empty for a release.
set(CRUCIBLE_VERSION_SUFFIX "")
set(CRUCIBLE_VERSION "${PROJECT_VERSION}${CRUCIBLE_VERSION_SUFFIX}")

# ---------------------------------------------------------------------------
# Standards & defaults
# ---------------------------------------------------------------------------
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# ---------------------------------------------------------------------------
# MSVC, for everything -- the dependencies included
#
# Up here because add_compile_options only reaches targets created after it,
# and the dependency step below is what creates llama.cpp. These used to sit
# further down, after every target in this file, and so applied to nothing.
#
# /Zc:__cplusplus is the one llama.cpp needs. Without it MSVC reports
# __cplusplus as 199711 whatever standard it is compiling, and llama-chat.cpp
# picks the type of its u8"" literals by that number: built as C++20 it got
# char8_t where it expected char, and did not compile.
#
# Scoped to C and C++ the way llama.cpp scopes its own, so nothing reaches the
# resource compiler, which takes neither.
# ---------------------------------------------------------------------------
if(MSVC)
    # The sources contain UTF-8 -- the crucible sprite's melt, the diamonds the
    # interface draws with. MSVC assumes the system code page without this
    # and mangles every one of them.
    add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX>:/utf-8>")
    add_compile_options("$<$<COMPILE_LANGUAGE:CXX>:/Zc:__cplusplus>")
    # The Visual Studio generator builds several projects at once but the
    # files inside each one at a time, unless asked: crucible_core is a
    # hundred of them, and the Windows build took twelve minutes where Linux
    # took six. /MP compiles a project's files side by side, and changes
    # nothing in what comes out. Ninja runs one compiler per file anyway.
    if(CMAKE_GENERATOR MATCHES "Visual Studio")
        add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX>:/MP>")
    endif()
endif()

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
    set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS Debug Release RelWithDebInfo MinSizeRel)
endif()

# Keep binaries in one predictable place: build/bin/crucible
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# ---------------------------------------------------------------------------
# Crucible options
# ---------------------------------------------------------------------------
# CRUCIBLE_BACKEND_DL is the normal way to build. ggml gets its dlopen-based
# backend loader, the CPU backend is emitted as a loadable module next to the
# binary, and CUDA/Vulkan are built later and on demand by the settings screen.
# Turning it OFF gives the old monolithic build: one static binary with at most
# one backend frozen in, selected by CRUCIBLE_CUDA / CRUCIBLE_VULKAN below. That
# mode exists for anyone who wants a single self-contained executable and is
# willing to decide the backend at compile time. It is no longer the fallback
# for filesystems without symlinks -- the loadable build works there now, see
# cmake/CrucibleUnversion.cmake.
option(CRUCIBLE_BACKEND_DL "Build with loadable GPU runtimes (recommended)" ON)

# Only consulted when CRUCIBLE_BACKEND_DL is OFF:
#   CRUCIBLE_CUDA   -> needs the CUDA toolkit (nvcc)
#   CRUCIBLE_VULKAN -> needs the Vulkan SDK + glslc + SPIR-V headers
option(CRUCIBLE_CUDA     "Monolithic build only: compile in the CUDA backend"   OFF)
option(CRUCIBLE_VULKAN   "Monolithic build only: compile in the Vulkan backend" OFF)
option(CRUCIBLE_NATIVE   "Tune the build for this exact CPU"       ON)
option(CRUCIBLE_WARNINGS "Enable a strict warning set for Crucible's own sources" ON)
option(CRUCIBLE_BUILD_TESTS "Build the unit tests" ON)
option(CRUCIBLE_BUILD_TOOLS "Build the developer tools (routebench)" ON)
option(CRUCIBLE_PAGE_PROBE "Developers only: let a script measure the page in the real window" OFF)


# Needed before the dependencies are configured: ggml decides where to install
# its backend modules while it is being added, so CRUCIBLE_LIBDIR has to exist by
# then.
include(GNUInstallDirs)
set(CRUCIBLE_LIBDIR ${CMAKE_INSTALL_LIBDIR}/crucible)

# How a binary names the directory it is in, for the library path baked into
# it. See "Where the loader looks" in the install section.
if(APPLE)
    set(CRUCIBLE_ORIGIN "@loader_path")
else()
    set(CRUCIBLE_ORIGIN "$ORIGIN")
endif()

include(cmake/CrucibleDependencies.cmake)

# MSVC, for Crucible's own targets only. After the dependencies, so windows.h
# in their sources is left the way they expect it, and before the first target
# below, since a definition added after a target is created never reaches it.
if(MSVC)
    # windows.h defines min and max as macros, which breaks std::min the moment
    # any header reaches it.
    add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN)
    # getenv, strerror and the like draw a "use the _s version" warning on
    # every call. The portable spelling is the one this code means.
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
endif()

# ---------------------------------------------------------------------------
# crucible_core -- everything that is not the window.
# Kept as its own library so the engine can be driven headlessly (tests, a
# future `crucible --repl`, or a daemon) without dragging a window toolkit
# along.
# ---------------------------------------------------------------------------
add_library(crucible_core STATIC
    # util: small standalone helpers with no Crucible dependencies
    src/util/text.cpp
    src/util/log.cpp
    src/util/file_lock.cpp
    src/util/format.cpp
    src/util/gguf.cpp
    src/util/diff.cpp
    src/util/model_name.cpp
    src/util/platform.cpp
    src/util/fonts.cpp
    src/market/hub.cpp
    src/market/downloads.cpp
    src/market/logos.cpp
    src/util/resources.cpp
    src/util/http.cpp
    src/util/workers.cpp
    src/util/subprocess.cpp
    src/util/sha256.cpp
    src/util/zip.cpp
    src/lab/python.cpp
    src/orchestra/link.cpp
    src/orchestra/package.cpp

    # config: what is on disk -- settings, paths, folder trust
    src/config/paths.cpp
    src/config/config.cpp
    src/config/config_io.cpp
    src/config/gpu_policy.cpp
    src/config/trust.cpp

    # runtime: the loadable compute backends and the devices they expose
    src/runtime/backend.cpp
    src/runtime/prebuilt.cpp
    src/runtime/llama_versions.cpp
    src/runtime/trial.cpp
    src/runtime/cuda_libraries.cpp
    src/runtime/registry.cpp
    src/runtime/builder.cpp
    src/runtime/devices.cpp

    # session: token accounting and per-project conversation history
    src/session/usage.cpp
    src/session/shelf.cpp
    src/session/store.cpp

    # lab: making a model rather than running one -- what a custom model is
    # made of, and browsing the hub for the pieces
    src/lab/recipe.cpp
    src/lab/hub.cpp
    src/lab/pyenv.cpp
    src/lab/mlx_runtime.cpp
    src/lab/trainer.cpp
    src/lab/condense.cpp
    src/lab/imatrix.cpp

    # routing: the expert roster, the two routers, and the command list
    src/routing/expert.cpp
    src/routing/router.cpp
    src/routing/benchmark.cpp

    # llm: everything that touches llama.cpp
    src/llm/model_catalog.cpp
    src/llm/model_shape.cpp
    src/llm/reasoning.cpp
    src/llm/response_filter.cpp
    src/llm/harmony.cpp
    src/llm/bare_calls.cpp
    src/llm/turn_end.cpp
    src/tools/web_search.cpp
    src/tools/attachments.cpp
    src/tools/pdf_text.cpp
    src/tools/office_binary.cpp
    src/tools/workshop.cpp
    src/tools/native_tools.cpp
    # tools, beyond the folder: version control, the web, the screen, programs
    # left running, and a page of the project made showable
    src/tools/git.cpp
    src/tools/fetch.cpp
    src/tools/computer.cpp
    src/tools/processes.cpp
    src/tools/terminal.cpp
    src/tools/preview.cpp
    src/tools/apps.cpp
    src/tools/mcp.cpp
    src/kit/kit.cpp
    src/app/starter.cpp
    src/app/self_source.cpp
    src/app/relocate.cpp
    src/llm/sampling.cpp
    src/llm/decode.cpp
    src/llm/loaded_model.cpp
    src/llm/open_chat.cpp
    src/llm/batch_chat.cpp
    src/llm/remote_model.cpp
    src/llm/spend.cpp
    src/llm/prices.cpp
    src/llm/mlx_delegator.cpp
    src/llm/mlx_model.cpp
    src/llm/model_host.cpp
    src/llm/weights.cpp

    # runner: the runtimes there are besides llama.cpp, fetched and started
    src/runner/format.cpp
    src/runner/machine.cpp
    src/runner/cards.cpp
    src/runner/catalog.cpp
    src/runner/ollama.cpp
    src/runner/installs.cpp
    src/runner/server.cpp

    # engine: the delegation loop and the state the UI reads
    src/engine/overflow.cpp
    src/engine/state.cpp
    src/engine/engine.cpp
    src/engine/engine_chat.cpp
    src/engine/engine_bench.cpp
    src/engine/engine_serve.cpp
    src/engine/leases.cpp

    # serve: a model offered to other programs, in OpenAI's shape
    src/serve/server.cpp
    src/serve/tls.cpp

    # app: process-level actions that are not the window
    # api: the one JSON door every interface comes through
    src/api/surface.cpp
    src/api/wire.cpp
    src/api/methods_conversation.cpp
    src/api/methods_project.cpp
    src/api/methods_roster.cpp
    src/api/methods_settings.cpp
    src/api/methods_market.cpp
    src/api/methods_bench.cpp
    src/api/methods_install.cpp
    src/api/methods_runners.cpp
    src/api/methods_lab.cpp
    src/api/methods_source.cpp

    src/app/cli.cpp
    src/app/uninstall.cpp
    src/app/setup_trainer.cpp
    src/app/setup_runtimes.cpp
    src/app/setup.cpp
    src/app/update.cpp
)
add_library(crucible::core ALIAS crucible_core)

target_include_directories(crucible_core PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)

target_link_libraries(crucible_core
    PUBLIC  llama nlohmann_json::nlohmann_json
    PRIVATE Threads::Threads crucible_miniz crucible_httplib crucible_llama_chat)
# llama-ext.h, llama.cpp's staging header: the only place it says what a load
# would put on each card. See measured_need in src/llm/model_host.cpp.
target_include_directories(crucible_core SYSTEM PRIVATE "${llama_SOURCE_DIR}/src")
# ggml-backend-impl.h, ggml's own: how large a block of a card's kind of memory
# is asked for. See PinnedInPieces in src/llm/weights.cpp.
target_include_directories(crucible_core SYSTEM PRIVATE "${llama_SOURCE_DIR}/ggml/src")
# Pictures, for a model on this machine that has a projector beside it. See
# LoadedModel::chat_with_pictures.
if(TARGET mtmd)
    target_link_libraries(crucible_core PRIVATE mtmd)
    target_compile_definitions(crucible_core PRIVATE CRUCIBLE_HAS_MTMD)
endif()
# Every card is loaded at once, where the llama.cpp fetched could be told to
# hand its weights over. See cmake/CrucibleLlama.cmake.
if(CRUCIBLE_OWN_WEIGHTS)
    target_compile_definitions(crucible_core PRIVATE CRUCIBLE_OWN_WEIGHTS)
endif()
# ShellExecuteW: opening a program Crucible made as the person's own, not as
# a child of Crucible's. See src/tools/apps.cpp. GDI and CoreText: the fonts
# installed, for the Font setting. See src/util/fonts.cpp. SetupAPI: each
# card's PCIe link, from its device properties. See src/runtime/devices.cpp.
# IP Helper: this machine's addresses, for the certificate the API server
# makes for itself. See src/serve/tls.cpp.
if(WIN32)
    target_link_libraries(crucible_core PRIVATE shell32 gdi32 user32 setupapi iphlpapi)
elseif(APPLE)
    target_link_libraries(crucible_core PRIVATE "-framework CoreText" "-framework CoreFoundation")
endif()

# The orchestrator package, compiled in. See src/orchestra/package.cpp.
target_sources(crucible_core PRIVATE ${CRUCIBLE_ORCHESTRATOR_CPP})

# The MLX delegator's helper, compiled in like the orchestrator, and written
# out beside the training environment when an MLX model is the delegator. See
# src/llm/mlx_delegator.cpp.
target_sources(crucible_core PRIVATE ${CRUCIBLE_MLX_DELEGATOR_CPP} ${CRUCIBLE_OPENVINO_SERVE_CPP})

# The fine-tuning script, compiled in. Absent only if someone deleted it from
# the source tree; the trainer then reports that rather than writing a file
# that is not there.
if(CRUCIBLE_TRAINER_CPP)
    target_sources(crucible_core PRIVATE ${CRUCIBLE_TRAINER_CPP})
    target_compile_definitions(crucible_core PUBLIC CRUCIBLE_HAS_TRAINER_SCRIPT)
else()
    message(WARNING "scripts/trainer/finetune.py not found; training will be unavailable")
endif()

# llama.cpp's GGUF converter, compiled in for the trainer to export with. See
# cmake/CrucibleDependencies.cmake.
if(CRUCIBLE_CONVERTER_CPP)
    target_sources(crucible_core PRIVATE ${CRUCIBLE_CONVERTER_CPP})
    target_compile_definitions(crucible_core PUBLIC CRUCIBLE_HAS_CONVERTER)
endif()

# What nearly every file of Crucible's includes, parsed once for the target
# rather than once a file, under MSVC only. The Windows builds were the long
# pole of a release, twelve minutes each on four cores already all busy, most
# of it parsing the standard library and nlohmann/json again for each of a
# hundred files. Linux and macOS compile every file on its own includes, so
# one that forgets a header still fails there rather than passing here.
# C++ only, and nothing from windows.h, whose macros some files set up first.
set(CRUCIBLE_PRECOMPILED
    "$<$<COMPILE_LANGUAGE:CXX>:<algorithm$<ANGLE-R>>"
    "$<$<COMPILE_LANGUAGE:CXX>:<chrono$<ANGLE-R>>"
    "$<$<COMPILE_LANGUAGE:CXX>:<cstdint$<ANGLE-R>>"
    "$<$<COMPILE_LANGUAGE:CXX>:<filesystem$<ANGLE-R>>"
    "$<$<COMPILE_LANGUAGE:CXX>:<functional$<ANGLE-R>>"
    "$<$<COMPILE_LANGUAGE:CXX>:<map$<ANGLE-R>>"
    "$<$<COMPILE_LANGUAGE:CXX>:<memory$<ANGLE-R>>"
    "$<$<COMPILE_LANGUAGE:CXX>:<mutex$<ANGLE-R>>"
    "$<$<COMPILE_LANGUAGE:CXX>:<optional$<ANGLE-R>>"
    "$<$<COMPILE_LANGUAGE:CXX>:<string$<ANGLE-R>>"
    "$<$<COMPILE_LANGUAGE:CXX>:<string_view$<ANGLE-R>>"
    "$<$<COMPILE_LANGUAGE:CXX>:<thread$<ANGLE-R>>"
    "$<$<COMPILE_LANGUAGE:CXX>:<unordered_map$<ANGLE-R>>"
    "$<$<COMPILE_LANGUAGE:CXX>:<vector$<ANGLE-R>>"
    "$<$<COMPILE_LANGUAGE:CXX>:<nlohmann/json.hpp$<ANGLE-R>>")
# Off where a compiler cache keeps whole objects instead (Windows CI), since
# no cache can keep a file built on a precompiled header: there the header
# made Crucible's own files the one part compiled every time.
option(CRUCIBLE_PRECOMPILE_HEADERS "Parse the common headers once a target, under MSVC" ON)
if(MSVC AND CRUCIBLE_PRECOMPILE_HEADERS)
    target_precompile_headers(crucible_core PRIVATE ${CRUCIBLE_PRECOMPILED})
endif()

# The notices, compiled in so `crucible --licenses` can print them on a
# machine that has only the binary.
if(CRUCIBLE_NOTICES_CPP)
    target_sources(crucible_core PRIVATE ${CRUCIBLE_NOTICES_CPP})
    target_compile_definitions(crucible_core PUBLIC CRUCIBLE_HAS_NOTICES)
else()
    message(WARNING "packaging/licenses/NOTICES.txt not found; "
                    "crucible --licenses will have nothing to print")
endif()

target_compile_definitions(crucible_core PUBLIC
    CRUCIBLE_VERSION="${CRUCIBLE_VERSION}"
    # The runtime builder compiles GPU backends from this exact llama.cpp tag.
    # A backend built from a different one would load and then crash on the
    # first tensor, so the tag the binary was built against travels with it.
    CRUCIBLE_LLAMA_TAG="${CRUCIBLE_LLAMA_TAG}")

# On Windows, a program's plain strings are read in the ANSI code page unless
# its manifest says UTF-8 -- and every string Crucible has is UTF-8. See
# packaging/windows/crucible.manifest.
function(crucible_utf8_manifest target)
    if(MSVC)
        target_sources(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/packaging/windows/crucible.manifest)
    else()
        target_sources(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/packaging/windows/manifest.rc)
    endif()
endfunction()

# ---------------------------------------------------------------------------
# crucible -- the program, as a runtime
#
# The program is a loadable module, crucible_program, with the llama.cpp it is
# built with beside it, and `crucible` in bin/ is a launcher that chooses which
# such runtime to load (see src/launcher/launcher.cpp). So a newer llama.cpp is
# a runtime to download and choose, as LM Studio's are, not a new Crucible.
# The launcher links no ggml: one process holds one, and it is the runtime's.
# ---------------------------------------------------------------------------
add_library(crucible_program MODULE
    src/gui/main.cpp
    src/gui/app.cpp
    src/gui/crash.cpp
    src/gui/window.cpp)
target_compile_definitions(crucible_program PRIVATE CRUCIBLE_AS_MODULE)
target_link_libraries(crucible_program PRIVATE crucible::core)
set_target_properties(crucible_program PROPERTIES
    OUTPUT_NAME crucible-program
    LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# The launcher: the runtime's file name and this Crucible's version, the data
# folder's rules (src/config/paths.cpp) to find a chosen runtime in, and
# whether the last start on it went well (src/runtime/trial.cpp).
function(crucible_launcher target module)
    add_executable(${target} src/launcher/launcher.cpp src/config/paths.cpp src/runtime/trial.cpp)
    target_include_directories(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_compile_definitions(${target} PRIVATE
        CRUCIBLE_MODULE_FILE="$<TARGET_FILE_NAME:${module}>"
        CRUCIBLE_VERSION="${CRUCIBLE_VERSION}")
    target_link_libraries(${target} PRIVATE ${CMAKE_DL_LIBS})
    add_dependencies(${target} ${module})
endfunction()
crucible_launcher(crucible crucible_program)
# Which llama.cpp the runtime beside the launcher was built with, for the
# program to say what it can go back to. See runtime/llama_versions.hpp.
file(WRITE "${CMAKE_BINARY_DIR}/bin/llama-tag" "${CRUCIBLE_LLAMA_TAG}\n")

# The platform's own file dialog: one function, and the implementation that
# belongs to wherever this is being built. See src/gui/dialogs.hpp. And the
# paths of files dropped on the window, which only GTK will say: see
# src/gui/drops.hpp. And the close that waits while work is unsaved: see
# src/gui/closing.hpp.
if(WIN32)
    target_sources(crucible_program PRIVATE src/gui/dialogs_win.cpp src/gui/drops_none.cpp src/gui/closing_win.cpp)
    # IFileOpenDialog is COM: ole32 makes the object, uuid names its class.
    # dbghelp: a crash's stack by name, in crash.log. See src/gui/crash.hpp.
    target_link_libraries(crucible_program PRIVATE ole32 uuid shell32 dbghelp)
    # The manifest and the icon go on what is run: the launcher.
    crucible_utf8_manifest(crucible)
    # The icon, inside the program. See packaging/windows/icon.rc.in.
    set(CRUCIBLE_ICON_ICO "${CMAKE_CURRENT_SOURCE_DIR}/packaging/icons/crucible.ico")
    configure_file(packaging/windows/icon.rc.in "${CMAKE_CURRENT_BINARY_DIR}/crucible_icon.rc" @ONLY)
    target_sources(crucible PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/crucible_icon.rc")
elseif(APPLE)
    target_sources(crucible_program PRIVATE src/gui/dialogs_mac.cpp src/gui/drops_none.cpp src/gui/closing_mac.cpp)
    target_link_libraries(crucible_program PRIVATE "-framework AppKit")
else()
    target_sources(crucible_program PRIVATE src/gui/dialogs_gtk.cpp src/gui/drops_gtk.cpp src/gui/closing_gtk.cpp)
endif()

# ---------------------------------------------------------------------------
# crucible-engine: the same session with no window, which cruciblecli drives
# over a pipe. See src/gui/headless.cpp and cli/. It links nothing of a desktop,
# so the terminal download runs on a machine that has none.
# ---------------------------------------------------------------------------
add_library(crucible_engine_program MODULE
    src/gui/main.cpp
    src/gui/app.cpp
    src/gui/crash.cpp
    src/gui/headless.cpp)
target_compile_definitions(crucible_engine_program PRIVATE CRUCIBLE_HEADLESS CRUCIBLE_AS_MODULE)
target_link_libraries(crucible_engine_program PRIVATE crucible::core)
set_target_properties(crucible_engine_program PROPERTIES
    OUTPUT_NAME crucible-engine-program
    LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
crucible_launcher(crucible-engine crucible_engine_program)
if(WIN32)
    target_link_libraries(crucible_engine_program PRIVATE shell32 dbghelp)
    crucible_utf8_manifest(crucible-engine)
endif()

# ---------------------------------------------------------------------------
# Warnings -- applied only to our own targets, never to the vendored deps.
# ---------------------------------------------------------------------------
if(CRUCIBLE_WARNINGS AND (CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang"))
    set(_crucible_warnings
        -Wall -Wextra -Wpedantic
        -Wshadow -Wnon-virtual-dtor -Wcast-align
        -Wunused -Woverloaded-virtual -Wdouble-promotion)
    target_compile_options(crucible_core PRIVATE ${_crucible_warnings})
    target_compile_options(crucible_program PRIVATE ${_crucible_warnings})
    target_compile_options(crucible_engine_program PRIVATE ${_crucible_warnings})
    target_compile_options(crucible        PRIVATE ${_crucible_warnings})
    target_compile_options(crucible-engine PRIVATE ${_crucible_warnings})
endif()

# ---------------------------------------------------------------------------
# Tools
#
# crucible-routebench measures how well a candidate delegator picks subjects,
# which is the thing that decides whether Crucible works well. Built by default
# because it is small and it is how you evaluate a new router model.
# ---------------------------------------------------------------------------
if(CRUCIBLE_BUILD_TOOLS)
    add_executable(crucible-routebench tools/routebench.cpp)
    target_link_libraries(crucible-routebench PRIVATE crucible::core)
    if(CRUCIBLE_WARNINGS AND (CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang"))
        target_compile_options(crucible-routebench PRIVATE ${_crucible_warnings})
    endif()
    # crucible-smoke: one prompt through the whole engine with no window, for
    # a platform's prompt path where a window cannot be opened, and what CI
    # runs on each system: a model loaded and swapped on the runtime an
    # install fetches, and a made app reloaded in its own window.
    add_executable(crucible-smoke tools/smoke.cpp)
    target_link_libraries(crucible-smoke PRIVATE crucible::core)
    if(CRUCIBLE_WARNINGS AND (CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang"))
        target_compile_options(crucible-smoke PRIVATE ${_crucible_warnings})
    endif()
    # crucible-loadbench: how long models take to load, swap and answer, on
    # the config Crucible would read.
    add_executable(crucible-loadbench tools/loadbench.cpp)
    target_link_libraries(crucible-loadbench PRIVATE crucible::core)
    if(CRUCIBLE_WARNINGS AND (CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang"))
        target_compile_options(crucible-loadbench PRIVATE ${_crucible_warnings})
    endif()
    # crucible-soak: the engine for as long as it is let run, turn after turn,
    # with what the process holds written after each. Linux only: it reads
    # /proc for what it measures and for the orchestrator it kills.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_executable(crucible-soak tools/soak.cpp)
        target_link_libraries(crucible-soak PRIVATE crucible::core)
        if(CRUCIBLE_WARNINGS AND (CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang"))
            target_compile_options(crucible-soak PRIVATE ${_crucible_warnings})
        endif()
    endif()
endif()

# ---------------------------------------------------------------------------
# Tests
#
# These cover the parts that need no model on disk, so `ctest` runs in under a
# second on a clean checkout and is safe to gate CI on.
# ---------------------------------------------------------------------------
if(CRUCIBLE_BUILD_TESTS)
    enable_testing()
    add_executable(crucible_tests
        tests/test_main.cpp
        tests/test_routing.cpp
        tests/test_tools.cpp
        tests/test_config.cpp
        tests/test_devices.cpp
        tests/test_runtime.cpp
        tests/test_trial.cpp
        tests/test_model_fit.cpp
        tests/test_weights.cpp
        tests/test_session.cpp
        tests/test_transcript_edits.cpp
        tests/test_overflow.cpp
        tests/test_api.cpp
        tests/test_http.cpp
        tests/test_remote.cpp
        tests/test_reasoning.cpp
        tests/test_harmony.cpp
        tests/test_bare_calls.cpp
        tests/test_turn_end.cpp
        tests/test_terminal.cpp
        tests/test_lab.cpp
        tests/test_mlx_delegator.cpp
        tests/test_trainer.cpp
        tests/test_prebuilt.cpp
        tests/test_update.cpp
        tests/test_uninstall.cpp
        tests/test_attachments.cpp
        tests/test_spelling.cpp
        tests/test_orchestra.cpp
        tests/test_chat.cpp
        tests/test_build.cpp
        tests/test_source.cpp
        tests/test_kit.cpp
        tests/test_market.cpp
        tests/test_mcp.cpp
        tests/test_server.cpp
        tests/test_bench.cpp
        tests/test_runners.cpp)
    target_link_libraries(crucible_tests PRIVATE crucible::core)
    # What the tests run models on in place of another runtime: a program that
    # is started as one is, and has no model in it.
    add_executable(crucible_stand_in tests/stand_in_runtime.cpp)
    target_link_libraries(crucible_stand_in PRIVATE crucible_httplib nlohmann_json::nlohmann_json Threads::Threads)
    add_dependencies(crucible_tests crucible_stand_in)
    target_compile_definitions(crucible_tests PRIVATE CRUCIBLE_STAND_IN="$<TARGET_FILE:crucible_stand_in>")
    # An archive the shelf writes is read back with miniz, as strict a
    # reader as any.
    target_link_libraries(crucible_tests PRIVATE crucible_miniz)
    # The interface's markdown, syntax coloring and diffs are JavaScript now.
    # They are tested by running ui/render.js in JavaScriptCore -- the same
    # engine the webview uses -- rather than left untested for being on the
    # other side of the language boundary.
    if(CRUCIBLE_JSC_FOUND AND CRUCIBLE_RENDER_CPP)
        target_sources(crucible_tests PRIVATE tests/test_ui_js.cpp
                       ${CRUCIBLE_RENDER_CPP} ${CRUCIBLE_WEBUI_CPP})
        add_dependencies(crucible_tests crucible_page)
        if(CRUCIBLE_KATEX_JS_CPP)
            target_sources(crucible_tests PRIVATE ${CRUCIBLE_KATEX_JS_CPP})
            target_compile_definitions(crucible_tests PRIVATE CRUCIBLE_HAS_KATEX_JS)
        endif()
        target_include_directories(crucible_tests PRIVATE ${JSC_INCLUDE_DIRS})
        target_link_libraries(crucible_tests PRIVATE ${JSC_LIBRARIES})
        target_link_directories(crucible_tests PRIVATE ${JSC_LIBRARY_DIRS})
        # The webview library's own script is read out of its header, to be
        # run with what replaces part of it (crucible/tools/page_calls.hpp).
        if(CRUCIBLE_HAS_WEBVIEW)
            target_compile_definitions(crucible_tests PRIVATE
                CRUCIBLE_WEBVIEW_HEADER="${webview_SOURCE_DIR}/core/include/webview/webview.h")
        endif()
    endif()
    # dbghelp turns a crash address into a function name, for the report
    # tests/test_main.cpp prints on Windows -- where a crash otherwise reaches
    # the log as one line from CTest and nothing else.
    if(WIN32)
        target_link_libraries(crucible_tests PRIVATE dbghelp)
        # The tests run with the code page the program does, so the one that
        # opens a file by a UTF-8 path checks the manifest as well.
        crucible_utf8_manifest(crucible_tests)
    endif()
    target_include_directories(crucible_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    # So the spelling lint can walk the project from wherever it is run.
    target_compile_definitions(crucible_tests
        PRIVATE CRUCIBLE_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    if(CRUCIBLE_WARNINGS AND (CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang"))
        target_compile_options(crucible_tests PRIVATE ${_crucible_warnings})
    endif()
    if(MSVC AND CRUCIBLE_PRECOMPILE_HEADERS)
        # Its own rather than crucible_core's: the tests are compiled with
        # definitions of their own, and a precompiled header has to match.
        target_precompile_headers(crucible_tests PRIVATE ${CRUCIBLE_PRECOMPILED})
    endif()
    add_test(NAME core COMMAND crucible_tests)
endif()

# ---------------------------------------------------------------------------
# Install
#
# A loadable-runtime build is no longer a single file: the binary sits in
# bin/ and llama.cpp's shared libraries in lib/crucible/. RPATH is what keeps
# `crucible` runnable from anywhere on PATH without LD_LIBRARY_PATH -- $ORIGIN
# is the directory of the binary itself, so bin/../lib/crucible resolves whether
# the prefix is ~/.local or /usr/local.
# ---------------------------------------------------------------------------
# Where the loader looks for llama.cpp's shared libraries.
#
# ELF and Mach-O take a search path baked into the binary, relative to the
# binary itself -- so bin/../lib/crucible resolves whether the prefix is
# ~/.local or /usr/local, and `crucible` runs from anywhere on PATH with no
# LD_LIBRARY_PATH. The two spell "the directory this binary is in" differently:
# $ORIGIN on Linux, @loader_path on macOS. macOS reads $ORIGIN as the name of a
# directory that does not exist, so an installed crucible there could not find
# libllama.dylib and would not start. CRUCIBLE_ORIGIN, set near the top, is
# whichever this platform uses.
#
# Windows has no such thing at all: it looks beside the executable, so there
# the DLLs are installed into bin/ and nothing has to be baked in.
# The runtimes find llama.cpp beside themselves, wherever they are: in
# lib/crucible/ where the installer put one, in the data folder where one was
# downloaded. The launchers load them by their full path and need nothing.
if(CRUCIBLE_BACKEND_DL AND NOT WIN32)
    set_target_properties(crucible_program crucible_engine_program PROPERTIES
        BUILD_RPATH   "${CRUCIBLE_ORIGIN}"
        INSTALL_RPATH "${CRUCIBLE_ORIGIN}")
endif()

# Everything Crucible installs goes in one component, and the install is run as
# `cmake --install build --component crucible`.
#
# That is not tidiness for its own sake. llama.cpp and ggml carry their own
# unconditional install rules -- libllama.so and libggml*.so straight into
# <prefix>/lib, plus ggml-config.cmake and ggml.pc -- written for people who
# are installing llama.cpp as a library. Crucible is not: it wants those shared
# objects in a private directory it can also delete again. Installing only
# this component leaves those rules unexecuted, so a system-wide install
# cannot drop a libllama.so into /usr/local/lib that shadows someone else's,
# and `crucible --uninstall` really does remove everything it put down.
set(CRUCIBLE_INSTALL_COMPONENT crucible)

install(TARGETS crucible
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        COMPONENT ${CRUCIBLE_INSTALL_COMPONENT})
# The runtime the installer brings, beside llama.cpp's libraries: lib/crucible
# on Linux and macOS, bin/ on Windows, where a DLL is looked for beside the
# program.
if(WIN32)
    set(_crucible_runtime_dir ${CMAKE_INSTALL_BINDIR})
else()
    set(_crucible_runtime_dir ${CRUCIBLE_LIBDIR})
endif()
install(TARGETS crucible_program
        LIBRARY DESTINATION ${_crucible_runtime_dir} COMPONENT ${CRUCIBLE_INSTALL_COMPONENT}
        RUNTIME DESTINATION ${_crucible_runtime_dir} COMPONENT ${CRUCIBLE_INSTALL_COMPONENT})
install(FILES "${CMAKE_BINARY_DIR}/bin/llama-tag" DESTINATION ${_crucible_runtime_dir}
        COMPONENT ${CRUCIBLE_INSTALL_COMPONENT})

# The terminal download is its own component: the engine, the libraries it
# needs and nothing of the window. packaging/cli/package.sh adds cruciblecli,
# which cargo builds, and makes the archive install-cli.sh fetches.
set(CRUCIBLE_CLI_COMPONENT cli)
install(TARGETS crucible-engine
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        COMPONENT ${CRUCIBLE_CLI_COMPONENT})
install(TARGETS crucible_engine_program
        LIBRARY DESTINATION ${_crucible_runtime_dir} COMPONENT ${CRUCIBLE_CLI_COMPONENT}
        RUNTIME DESTINATION ${_crucible_runtime_dir} COMPONENT ${CRUCIBLE_CLI_COMPONENT})
install(FILES "${CMAKE_BINARY_DIR}/bin/llama-tag" DESTINATION ${_crucible_runtime_dir}
        COMPONENT ${CRUCIBLE_CLI_COMPONENT})
# --- the desktop entry ------------------------------------------------------
#
# What puts Crucible in the application menu. Linux only: macOS wants an .app
# bundle and Windows a Start Menu shortcut, and neither is a .desktop file --
# both are made by the installers.
#
# The Exec line is the absolute installed path rather than the bare name. The
# usual prefix is ~/.local, which a login shell puts on PATH and a desktop
# launcher very often does not -- a bare "crucible" there is an icon that
# silently does nothing when clicked.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(CRUCIBLE_GUI_EXEC "${CMAKE_INSTALL_FULL_BINDIR}/crucible")
    configure_file(packaging/linux/crucible.desktop.in
                   "${CMAKE_CURRENT_BINARY_DIR}/crucible.desktop" @ONLY)
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/crucible.desktop"
            DESTINATION "${CMAKE_INSTALL_DATAROOTDIR}/applications"
            COMPONENT ${CRUCIBLE_INSTALL_COMPONENT})
    # hicolor/scalable is the theme every desktop falls back to, so one SVG
    # covers every icon size the panel, dock and menu ask for.
    install(FILES packaging/icons/crucible.svg
            DESTINATION "${CMAKE_INSTALL_DATAROOTDIR}/icons/hicolor/scalable/apps"
            COMPONENT ${CRUCIBLE_INSTALL_COMPONENT})
endif()

# The webview interface, when this build has one. Added to the program rather
# than to the core library: it is a way of drawing Crucible, and crucible_core
# is what any other way of driving it would share.
if(CRUCIBLE_HAS_WEBVIEW AND CRUCIBLE_WEBUI_CPP)
    target_sources(crucible_program PRIVATE ${CRUCIBLE_WEBUI_CPP})
    add_dependencies(crucible_program crucible_page)
    target_compile_definitions(crucible_program PRIVATE CRUCIBLE_HAS_WEB_INDEX CRUCIBLE_HAS_WEBVIEW)
    if(CRUCIBLE_PAGE_PROBE)
        target_compile_definitions(crucible_program PRIVATE CRUCIBLE_PAGE_PROBE)
    endif()
    target_link_libraries(crucible_program PRIVATE webview::core_static)
    # The page draws in the same typeface the window did and shows the same
    # flame, both handed over as data URIs rather than hoped for from the
    # system or looked for on disk.
    if(TARGET crucible_fonts)
        target_link_libraries(crucible_program PRIVATE crucible_fonts)
    endif()
    if(CRUCIBLE_MARK_CPP)
        target_sources(crucible_program PRIVATE ${CRUCIBLE_MARK_CPP})
        target_compile_definitions(crucible_program PRIVATE CRUCIBLE_HAS_EMBEDDED_MARK)
    endif()
    message(STATUS "web interface: compiled in")
else()
    message(FATAL_ERROR
        "The interface could not be built, and it is the program's only one.\n"
        "On Debian and Ubuntu: sudo apt-get install libwebkit2gtk-4.1-dev\n"
        "On Fedora: sudo dnf install webkit2gtk4.1-devel")
endif()

# crucible-app: the window a program Crucible made runs in, once it is
# packaged -- a page, its name, and a place for its data. Built with Crucible
# and installed beside it, because packaging an app is copying this next to
# the app's page. Nothing of Crucible's own is linked in: no models, no
# engine, so the program it becomes is small and runs on a machine that has
# never had Crucible on it. See tools/app_runner.cpp and src/tools/apps.cpp.
if(CRUCIBLE_HAS_WEBVIEW)
    add_executable(crucible-app tools/app_runner.cpp)
    target_link_libraries(crucible-app PRIVATE webview::core_static nlohmann_json::nlohmann_json)
    # webkit_env.hpp, which it shares with Crucible's own window, and
    # crucible/tools/page_storage.hpp and page_calls.hpp, which it shares
    # with the preview and the window.
    target_include_directories(crucible-app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/gui
                                                    ${CMAKE_CURRENT_SOURCE_DIR}/include)
    if(WIN32)
        set_target_properties(crucible-app PROPERTIES WIN32_EXECUTABLE TRUE)
        # UTF-8 for its narrow strings, as Crucible's own: the data folder is
        # under a home folder whose name may be anybody's.
        crucible_utf8_manifest(crucible-app)
    endif()
    install(TARGETS crucible-app
            RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
            COMPONENT ${CRUCIBLE_INSTALL_COMPONENT})
    # /preview can package a page as an app from the terminal too.
    install(TARGETS crucible-app
            RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
            COMPONENT ${CRUCIBLE_CLI_COMPONENT})
    # Packaging is tested with the real runner beside the test binary, and
    # crucible-smoke --app makes a program of it and opens that.
    if(TARGET crucible_tests)
        add_dependencies(crucible_tests crucible-app)
    endif()
    if(TARGET crucible-smoke)
        add_dependencies(crucible-smoke crucible-app)
    endif()
endif()

if(CRUCIBLE_BUILD_TOOLS)
    install(TARGETS crucible-routebench
            RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
            COMPONENT ${CRUCIBLE_INSTALL_COMPONENT})
endif()

if(CRUCIBLE_BACKEND_DL)
    # llama.cpp's core libraries. Beside the binary on Windows, where that is
    # the only place the loader looks; in Crucible's own lib directory
    # everywhere else, where the RPATH above points at it.
    foreach(_lib llama ggml ggml-base mtmd)
        if(TARGET ${_lib})
            # These targets carry a PUBLIC_HEADER list for people who install
            # llama.cpp as a library. Crucible only wants the binary, so clear
            # it rather than scatter llama.cpp's headers through the prefix.
            # mtmd also has a PRIVATE_HEADER (its debug header), which a rule
            # without a place for it warns about at every configure. Cleared
            # for the same reason.
            set_target_properties(${_lib} PROPERTIES PUBLIC_HEADER "" PRIVATE_HEADER "")
            # COMPONENT is repeated per artifact kind on purpose. Everything
            # after LIBRARY/RUNTIME applies to that kind alone, so a single
            # trailing COMPONENT would attach to RUNTIME and leave the LIBRARY
            # rule in the default "Unspecified" component -- which
            # `--install --component crucible` never installs. That is exactly
            # how these shared objects went missing: the binaries landed, the
            # libraries they need did not, and crucible would not start.
            install(TARGETS ${_lib}
                    LIBRARY DESTINATION ${CRUCIBLE_LIBDIR}
                            COMPONENT ${CRUCIBLE_INSTALL_COMPONENT}
                    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
                            COMPONENT ${CRUCIBLE_INSTALL_COMPONENT})
            install(TARGETS ${_lib}
                    LIBRARY DESTINATION ${CRUCIBLE_LIBDIR}
                            COMPONENT ${CRUCIBLE_CLI_COMPONENT}
                    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
                            COMPONENT ${CRUCIBLE_CLI_COMPONENT})
        endif()
    endforeach()

    # No backend modules are installed, because none are built: see the
    # GGML_CPU comment in cmake/CrucibleDependencies.cmake. A fresh install has
    # an empty runtimes directory and the settings screen fills it.
endif()

# ---------------------------------------------------------------------------
# Configuration summary
# ---------------------------------------------------------------------------
message(STATUS "")
message(STATUS "  Crucible ${CRUCIBLE_VERSION}")
message(STATUS "  ------------------------------------------")
message(STATUS "  build type    : ${CMAKE_BUILD_TYPE}")
message(STATUS "  compiler      : ${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}")
message(STATUS "  native tuning : ${CRUCIBLE_NATIVE}")
message(STATUS "  tests         : ${CRUCIBLE_BUILD_TESTS}")
if(CRUCIBLE_BACKEND_DL)
    message(STATUS "  runtimes      : loadable, none built in -- add them from settings")
else()
    message(STATUS "  runtimes      : compiled in -- CUDA=${CRUCIBLE_CUDA} Vulkan=${CRUCIBLE_VULKAN}")
    if(NOT CRUCIBLE_CUDA AND NOT CRUCIBLE_VULKAN)
        message(STATUS "  -> CPU-only build with no way to add a GPU backend later.")
    endif()
endif()
message(STATUS "")
