# Contributing to Crucible

This page has the AI policy, how to build and test, where things live, and how
a change gets in.

## AI policy

I am open to AI and agentic coding, but the code written needs to follow
specific guidelines:

1. MUST be human readable, acceptable variable/function names.
2. Easily traceable, following a good program flow.
3. Contributor MUST look at/document code and code changes. You need to
   understand the code that is being written.

## Build

C++20, CMake 3.24+, git, and on Linux WebKitGTK (`libwebkit2gtk-4.1-dev` on
Debian and Ubuntu, `webkit2gtk4.1-devel` on Fedora). Dependencies are fetched
and pinned.

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(nproc)
sudo cmake --install build --component crucible
```

`build/bin/crucible` runs without the install step.

`cruciblecli`, the terminal program, is written in Rust. Run from the source
tree, it uses the engine in `build/bin`.

```sh
cargo build --release --locked --manifest-path cli/Cargo.toml
```

## Test

The tests want Python 3.10+ on PATH (or `CRUCIBLE_PYTHON`).

```sh
build/bin/crucible_tests                                   # C++ and the page
python3 -m unittest discover -s scripts/orchestrator/tests # the orchestrator
python3 -m unittest discover -s scripts/trainer/tests      # the fine-tuner
bash tests/test_install.sh && bash tests/test_uninstall.sh # the installers
cargo test --locked --manifest-path cli/Cargo.toml         # the terminal program
```

`crucible_tests` runs only the tests you name after it.

Every push is built and tested on Linux, macOS and Windows.
[docs/testing](docs/testing/README.md) says how to test a change or a release.

## Where things live

| Folder | What it holds |
|---|---|
| `src/`, `include/crucible/` | The program, in C++. `engine/` answers a prompt, `llm/` runs the models, `tools/` is what experts can do, `serve/` is the API server, and `api/` is what the page and the terminal program call. |
| `ui/` | The page in the window. Plain JavaScript and CSS, compiled into the program. |
| `scripts/` | Python. `orchestrator/` picks the expert and runs the loop, `trainer/` fine-tunes, and `mlx/` is the delegator on Apple silicon. |
| `cli/` | `cruciblecli`, in Rust. |
| `tests/` | The C++, page and installer tests. |
| `tools/` | Developer programs, such as `crucible-smoke`, which runs one prompt with no window. |
| `packaging/` | The installers, the runtimes, and the license notices they carry. |
| `cmake/` | The dependencies, each pinned to a version. |
| `docs/testing/` | How to test a change, and how to release. |

## How a change gets in

1. Branch from `next`, where the next release is worked on, and open the pull
   request against it. `main` is what was released last.
2. Keep a pull request to one change, and say in a short line what it does.
3. CI has to pass on all three systems.

And the rules it is held to, besides the AI policy:

- **No AI attribution in git.** Commit messages and pull requests carry no
  `Co-Authored-By` trailer or "generated with" line for an AI tool.
- **Write plainly.** Short sentences in American English, in code, comments,
  docs and on screen, with no em dashes and no middle dots as separators.
  `tests/test_spelling.cpp` checks the spelling.
- **Dependencies are pinned and credited.** A new one gets an exact version in
  `cmake/CrucibleDependencies.cmake`, a row in `THIRD_PARTY.md`, and its notice
  in `packaging/licenses/NOTICES.txt`.

## Releases

A version is released by tagging it. The steps are in
[docs/testing](docs/testing/README.md#releasing).
