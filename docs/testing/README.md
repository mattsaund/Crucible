# Testing Crucible

How to check a change, and how to check a release. Written for a Linux machine
with a GPU; the same steps work on macOS and Windows.

## Every change

Build it and run every suite. [CONTRIBUTING.md](../../CONTRIBUTING.md#test) has
the commands, and all of them must pass. CI runs them on Linux, macOS and
Windows for every push. A failed C++ test shows on the commit as an annotation
(case, file, line).

Some tests need a model to answer them, and are skipped without one. Any small
chat model will do, on a machine with a runtime in place, and `--models` runs
just those:

```sh
CRUCIBLE_TEST_MODEL=/path/to/LFM2.5-350M-Q4_K_M.gguf build/bin/crucible_tests --models
```

Optional, with a vision model and its `mmproj` file in the same folder:

```sh
CRUCIBLE_VISION_MODEL=/path/to/SmolVLM-256M-Instruct-Q8_0.gguf build/bin/crucible_tests
```

## Measuring speed

Four tools build beside the app, for timing it without a window:

```sh
build/bin/crucible-loadbench load delegator --cold         # one model in: where it went, how long
build/bin/crucible-loadbench chat "a question" "@seat more" # prompts through the whole engine
build/bin/crucible-smoke --bench model.gguf quick          # a Bench run, timed
build/bin/crucible-smoke --speed model.gguf                # its load, how fast it reads and writes
build/bin/crucible-soak --model a.gguf --minutes 30        # many turns, and what each leaves held
```

crucible-loadbench reads the config Crucible would (or `--config FILE`, a
copy of somebody else's) and leaves Crucible's own timings in crucible.log:
each load's planning, weights, context and projector. `--cold` drops the file
from the page cache first, on Linux. crucible-soak is Linux only and prints a
line per turn with the memory, threads and files the process holds after it,
so a leak is a column that climbs and a hang a turn that never ends. When
`heap_mib` climbs and `in_use_mib` does not, nothing is leaked: the memory was
freed, and the C library keeps it.

The window writes its own times to `crucible.log` too. It says how long each
part of the start took, how each model loaded (how much went to which card, and
how fast), and what held the window up: anything on its thread for more than
80 ms is a line that starts with `slow:`. `CRUCIBLE_SLOW_MS=16` sets another
limit. `CRUCIBLE_PLAIN_LOADS=1` loads models the way llama.cpp does by itself,
to compare the two.

`crucible-smoke --weigh model.gguf 8192 65536` loads nothing. It says what the
model would take of the cards at each context by llama.cpp's own dry run, and
what the file's header makes of it, which is asked first and has to be right
wherever it is sure. A line that ends in `WRONG` is one where it is not. Run it
over a folder of models after a change to `model_shape.cpp` or
`model_host.cpp`, and for a new llama.cpp.

Time a model on the cards it would really use, and the before and after in
the same conditions: the same card, the same temperature, nothing else on
the processor. A card held at its limit slows itself down, and two cards
under one fan heat each other.

## Before a release: the budgeting app

The acceptance test. Use the best model the machine runs: a 30B coder
(Qwen3-Coder-30B-A3B) or a provider key. A 14B coder works but is slow and
needs more nudging.

1. **Fresh start.** Move `~/.config/crucible` and `~/.local/share/crucible`
   aside, start Crucible. It fetches its Python, the runtimes, the kit
   (gh, Node, a headless browser, RapidOCR), and a model when there is none.
   Nothing to click.
2. **Ask for it.** In the chat box: *I need a budgeting software that gives
   me charts of my gross and net revenue.* The expert it is routed to works on
   it in the turn, reading, writing and running, until the app is there.
   - Each action shows above the reply, with its diff or its output.
   - When the next step wants another expert (a README for Writing, say),
     the turn says who takes over, and that expert carries on.
   - The status line is orange while it works.
   - The bottom right shows the model in memory (and the provider's cost,
     with a key).
3. **Use it.** Preview: type two numbers, press Save, see two bar charts.
4. **Change a color.** *Change the color from red to blue* (whatever color it
   came out). It is made, and the preview updates.
5. **Move a button.** *Move the Save button farther away from the side.*
   Then ask a question about it (*what does app.js do?*): it is answered, and
   knows the files the turns before it wrote.
6. **Ship it.** Make it an app. Open it from the applications menu, type
   numbers, Save, close it, open it again: the numbers are still there.
7. **Tune by eye.** Preview, Pick an element, change padding or color,
   Apply to source.

Note what failed and how long each step took.

## Before a release: the Models tab

1. **Search.** Models, type a name. Best match puts the used repositories
   first; Most likes and the others reorder it. Each row has its maker's
   logo, the original maker's for a repack (Qwen's on unsloth's Qwen); after
   a restart they show without being fetched again.
2. **Choose.** Open one: its quantizations, each marked Fits on GPU, Partial
   offload, CPU only or Too large, the suggested one starred.
3. **Download a small one** (SmolLM2-135M-Instruct, 270 MB). The bar fills,
   the file lands in `models/<author>/<repo>/`, the option says Downloaded.
4. **Cancel and resume.** Start a large one, Cancel: the part file goes.
   Start it again and close the window halfway; open Crucible and download
   it again: it carries on from where it stopped, and finishes.
5. **MLX** lists repositories too; on Linux and Windows each says Mac only.

## Before a release: Bench

1. **The board first.** Bench opens on the public board: the top models,
   each with a Download that opens it in Models on that file (or "here"),
   the chart with the top three, and every result, searchable.
2. **Run.** Add benchmark, pick a small model (LFM2.5-1.2B), Quick, every
   benchmark. A bar fills per benchmark, with how long is left at the pace of
   the model answering. The first run fetches
   the rows from Hugging Face; later ones read them from
   `bench/rows/`.
3. **Read it.** The result opens to each benchmark with its margin of error,
   and a wrong answer shows what the model said and what was read from it.
4. **Compare.** Compare two or three results: the spider chart, a color
   each, and the numbers under it.
5. **Stop.** Start another run and Stop it halfway: what finished is kept,
   marked stopped, and a benchmark that did not finish is not counted.
6. **Post** (on a test copy of the board, or delete the issue after): the
   dialog shows exactly what is sent. With `gh` signed in it opens an issue;
   the board's Action comments with the scores and `board.json` takes it.

## Before a release: condensing and the code editor

1. **Condense.** Create, Condense a model, pick a Q8: every size is listed
   with how it fits. Condense to Q4_K_M, then Test it. Then IQ2_XXS: it says
   it is running the model over sample text, then condenses. A second
   sampled size of the same model skips that step.
2. **Edit.** Open a project, then Code above the chat. Open two files,
   change one (the tab and the tree mark it), Ctrl+S. Ctrl+P finds a file by a few letters;
   Ctrl+Shift+F searches the project. While an expert writes a file that is
   open and changed, the editor says so and keeps your text.

## Before a release: the server

1. **On.** Settings, Server, On, with the delegator or a model. It says
   Running and shows `http://localhost:8338/v1`.
2. **Ask it.** `curl http://localhost:8338/v1/models`, then a chat completion,
   whole and with `"stream": true`. Both show under Recent.
3. **A key.** Set one: a request without `Authorization: Bearer <key>` gets
   401 in OpenAI's shape; with it, an answer.
4. **Beside a chat.** A request while a chat turn answers waits ("Waiting for
   the chat") and then answers.
5. **Off.** Turn it off: nothing answers on the port.

## Before a release that moves llama.cpp: an update

The first start after an update replaces every runtime. Start the new build
on a data folder the way the last release left it:

1. Unpack the last release's `runtime-*-<its tag>.tar.gz` for this machine
   into `~/.local/share/crucible/runtimes` under a scratch `HOME`, with
   NVIDIA's libraries in `runtimes/cuda`.
2. Write `runtimes/manifest.json` naming that tag for each backend:
   `{"cpu": {"llama_tag": "b10678"}, "cuda": {"llama_tag": "b10678"}}`.
3. Start the new build with that `HOME`. In `crucible.log`, every runtime
   says `loaded ... backend` after its download, with no restart.

`crucible --install-runtimes` does the same without a window.

## Before a release: the other runtimes

Settings, Runtimes, on a machine with a card. SmaLLM is 5 MB and up in seconds,
so it stands for the ones that are a program. Transformers stands for the ones
that are Python, and takes a few gigabytes.

1. **Install** SmaLLM. Its row counts up and then says its version. "Models run
   on" appears with GGUF on llama.cpp.
2. **Choose it** for GGUF and ask something. The seat says it is loading, the
   answer comes, and `nvidia-smi` shows `smallm` with the model on the card.
3. **One expert back** on llama.cpp, from Settings, Experts. Each answers on its
   own runtime, one after the other.
4. **Tools and embeddings** through the API server still answer: llama.cpp does
   those.
5. **Install Transformers** with a folder of Safetensors in the models folder.
   Its experts can be chosen now, where they were gray before.
6. **Download for it.** Models, format Safetensors, `Qwen/Qwen3-0.6B`: FP8 and
   GPTQ-Int8 stand beside BF16, and GPTQ-Int8 names the runtimes that read it,
   which Transformers is not one of. Format EXL3, `turboderp/Qwen3-0.6B-exl3`:
   one option for each size, and 4.0bpw goes to
   `turboderp/Qwen3-0.6B-exl3-4.0bpw` in the models folder. Format LiteRT,
   `litert-community/Qwen3-0.6B`: only the files a computer runs, none made for
   one phone's chip.
7. **Delete** one while its model is loaded. The answer that is being written
   is finished first, the model goes back to llama.cpp, and the folder under
   `runtimes/runners` is gone.
8. **An update.** `CRUCIBLE_RUNNERS_URL=file:///a/folder` reads releases from a
   folder in place of GitHub and PyPI, laid out as `tests/test_runners.cpp`
   does it.

The ones that compile for the card (KoboldCpp, llamafile, Ollama, vLLM, SGLang,
MAX) take one to two and a half minutes the first time, and say so. MAX compiles
for the first card in the machine whichever it is given, and its row says so
where the cards are of different kinds.

## Where to look when something goes wrong

| what | where |
|---|---|
| a conversation, turn by turn | `~/.local/share/crucible/projects/<project>/sessions/*.json` |
| what a failed EDIT tried | its action above the reply, opened |
| logs | `~/.local/share/crucible/crucible.log`, `crucible.previous.log` (the run before), `crash.log` |
| what another runtime printed | `~/.local/share/crucible/runtimes/runners/<runtime>/server.log` |
| what each round of a prompt was sent and said | the file `CRUCIBLE_TRACE` names, a line of JSON a round |
| chats' folders | `~/.crucible/Scratchpad` |
| settings | `~/.config/crucible/config.json` |

## Without a window

```sh
build/bin/crucible-smoke - model.gguf "a question"
build/bin/crucible-smoke --tasks config.json tasks.json    # prompts in projects of their own, one after another
```

Exits non-zero when the turn failed. `tasks.json` is a list of objects with an
`id`, the `project` folder, the `prompt` and how many `minutes` it may take, and
each is answered with a line of JSON. Read the replies as well as the files: a
job can leave the right files and end without a word.

## Releasing

1. Set the version in `CMakeLists.txt` (and `CRUCIBLE_VERSION_SUFFIX` beside
   it for a pre-release, such as `-pre.1`), `packaging/macos/dmg.sh`,
   `packaging/windows/crucible.iss`, `cli/Cargo.toml`, `cli/Cargo.lock` and
   `CHANGELOG.md`. `tests/test_install.sh` and `cargo test --locked` check that
   they agree.
2. Push `main`, and the tag once its checks have passed:
   `git push origin main`, then
   `git tag v1.0.0-pre.1 && git push origin v1.0.0-pre.1`.
   Every push is checked on all three systems, and its three installers are
   built and opened. The tag's run publishes the installers of the run that
   passed on its commit, which takes minutes; pushed together, before that
   run has passed, the tag's run checks the commit and builds them itself.
   It takes each prebuilt runtime from an earlier release whose note of how
   it was built (`runtime-*.tar.gz.recipe`) matches, building only those that
   changed. Everything goes on a draft, and the draft is published only if
   all of it passed, which makes a failed release one nobody sees. A tag with
   a dash in it is published as a pre-release: never Latest, so the website
   and the update check stay on the last release.
3. Put the release notes on: `gh release edit <tag> --notes-file <file>`.

## Seen on 2026-10-10

macOS, M4, 24 GB, no provider. The scenario got as far as step 3.

- **Qwen2.5-Coder-14B (GGUF).** 5 to 15 minutes a task. Fixed along the
  way: plans split into many tasks when one was asked for, a "check" written
  as a sentence and run as a command, edits that copied READ's line numbers,
  `RUN: RENDER:`, and new lines written after `>>>>>>> REPLACE` read as a
  deletion. Still weak: edits from memory instead of the file, and sometimes
  writes over a whole file.
- **gpt-oss-20b (MLX).** Plans in 30 seconds. Fixed: MLX models got no
  repetition penalty, so it looped; two EDITs in one reply. Still open: a
  WRITE sometimes arrives with no content, and it reads files with
  `RUN: sed -n` rather than READ.

Next: the whole scenario on a 30B coder or with a provider key.

## Seen on 2026-10-21

Linux (Arch, KDE Plasma on Wayland), an RTX 4070, 5060 Ti and 3060, 0.9.2.

- **gpt-oss-20b (GGUF, CUDA).** The budgeting app planned in 18 seconds and
  built in 2 minutes: 4 tasks, 3 files, the README task routed to Writing.
  Two rows typed into the preview showed in the table and the chart. Still
  open: "make the header blue" looped on `RUN: sed -n` and a grep for
  "green" until its rounds ran out; naming the file and the property worked.
- **LFM2.5-1.2B as delegator** sent a CSS change to the Writing seat.
- **Qwen3.8-27B (Q8_0)** split across the three cards with Dedicated VRAM
  only, and answered.
- **Updating from 0.9.1**, after the release: the first start loaded no
  runtime until a restart, in the window and in the installer. Every check
  above ran on fresh installs, which cannot show it. Fixed in 0.9.3, and the
  update test above is what finds it.

## Seen on 2026-10-23

Linux (Arch, KDE Plasma on Wayland), an RTX 4070, 5060 Ti and 3060, 0.9.4.

- **The Models tab** found, sorted and opened repositories from Hugging Face.
  A 258 MB GGUF downloaded at 73 MB/s; a 3.4 GB one, canceled, then stopped
  halfway by closing the window, carried on at the next start and finished
  with Hugging Face's SHA-256.
- **Picking an expert in the box** loaded it at once, kept it loaded between
  prompts with the delegator on demand, and freed it for the delegator when
  the box went back to Delegator.
- **The chat box** held still while typing during download progress; before,
  every push moved its top edge by about 2 pixels and back.

## Seen on 2026-10-26

Linux (Arch, KDE Plasma on Wayland), the 5060 Ti and 3060 (the 4070 left
alone), 0.9.5.

- **Condense.** LFM2.5-1.2B Q8_0 to Q4_K_M from Create: every size measured
  at once (the 27 GB Qwen3.8 Q8_0 too), the copy made in 3 seconds (697 MB),
  and it answered "Paris" in Test. flint's eleven sizes measure in 342 ms.
- **Bench, Quick, all nine.** The condensed LFM2.5 scored 60.7 overall in 9
  minutes at 356 tokens a second, every skill present. The first prompts
  showed "Answer: B" as their example, and the 1.2B answered B to nearly
  everything (30 of 50 on ARC); the format is now `Answer: $LETTER`, and ARC
  went from 64% to 86%.
- **A dataset page that would not come** (TruthfulQA, once) left that
  benchmark out without a word on screen. Pages are fetched before any model
  loads now, tried again over a minute and a half, and a result says what it
  missed.
- **Code.** A project opened from the Projects list; the tree, tabs, line
  numbers and colors drew. The colored layer ran past the bottom of the box
  on a long file (the numbers beside it set its height); fixed.
- **Create's Started and Finished** had been blank since 0.9.4.
- **The smallest sizes.** LFM2.5-1.2B Q8_0 to IQ2_XXS on the 4070 in 31
  seconds: 98 chunks of WikiText measured, 365 MB written. IQ1_M of it took
  7 seconds with the matrix kept. Both are badly hurt at 1.2B (IQ2_XXS knew
  Paris, not the Seine), which is what those sizes do to a small model.
  gpt-oss-20b measured on the 5060 Ti with every expert seen, and came out
  at 12.0 GB of 12.1: its 2880-wide rows do not divide into the 256-wide
  blocks, so llama.cpp falls back to IQ4_NL for most of it. The tab now
  offers a size only when the dry run says it shrinks.
- **The first sample pass** missed the last layer: llama.cpp takes only the
  last token through it unless every token's output is asked for. Fixed by
  asking.
- **An update over 0.9.4's runtimes**, whose NVIDIA libraries (CUDA 13.3.1)
  have no release file beside them: `--runtime-status` says CUDA active, two
  devices. Before the fix, CUDA would have been off until 1.4 GB came down
  again.
- **A split across two cards** (the 4070 and the 3060, Vulkan hidden):
  gpt-oss-20b went 4.7 GB onto the 4070, which also drives the desktop, and
  6.2 GB onto the 3060, every layer on a card, with the compute buffers
  exactly what the dry run said. It answered 17 times 23 in 10 seconds,
  load included.
- **Claude Haiku 5.5 through the Anthropic provider**, the key only in the
  environment: the model list (14), a reply, thinking shown, a picture read,
  READ in a trusted folder, and a build that wrote hello.html, for about half
  a cent in all. Found and fixed: a thinking reply's rate read 20,000 tokens
  a second, the delegator was loaded after every reply and to name chats
  while a provider's expert was chosen, and a lone `<br>` before a tool call
  was kept as the reply's first line.
- **Builds with gpt-oss on two cards** (the 4070 and the 3060, for the README
  pictures). At high effort in its 8K context it reached for apply_patch,
  then re-read files it had just read and wrote `...` into app.js; at medium
  effort the same change was made and committed. Its architect twice wrote a
  whole plan without the last brace. LFM2.5 as delegator matched no seat to
  "HTML editing", so the build made one with the config's worker model, the
  27B Qwen, which does not fit on two cards; a check task by Programming
  finished the change. Fixed along the way: the apply_patch hint, the plan
  reader, the tune panel's 19.200001px, and the bench clock that stood still
  while pages were fetched.

## Seen on 2026-10-26, 0.9.6

Linux (Arch, KDE Plasma on Wayland), the 4070 only: the 5060 Ti's and the
3060's fans read 0% under load, and the 3060 reached its 98 C shutdown
temperature in a routing run, so both were left alone.

- **A model larger than the card** (gpt-oss-20b, 12 GB at 8K, on the 4070
  with 8 GB free) failed with "unable to allocate CUDA0 buffer": with "Keep
  every layer on the GPU" off, every layer was still asked for. It now puts
  17 of 24 layers on the card and the rest on the processor, and answered.
- **The README's own example**, *A budgeting app that charts my gross and net
  revenue*, was answered by Writing instead of built: the words asked for no
  software with a verb. A described app is a build now. The build: 4 tasks, 5
  files, 13 minutes on gpt-oss partly on the processor, and the page worked.
- **The server**, LFM2.5 on the processor: the models list, a completion
  ("red, blue, and yellow") and a streamed one, each under Recent.
- **The loop guard.** gpt-oss-20b's IFEval at Quick took 7 minutes instead of
  hours; all 29 replies it stopped were the same lines over ("We'll mention
  the product."), and a second run on the same card gave the same 25 of 50.
- **Not seen:** a Dolphin copy pasted on the native Wayland session (checked
  on X11 only).
