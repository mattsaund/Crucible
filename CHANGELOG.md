# Changelog

Crucible is versioned `MAJOR.MINOR.PATCH`, and a pre-release adds `-pre.N`. A
release is a `v`-prefixed tag on GitHub, which publishes the installers for
macOS, Windows and Linux that its commit's checks built. Running Crucible checks
for a newer release once a day and says so in **Settings, About**, where Update
now installs it and keeps your config, models and history.

## 1.8.0 (2026-12-23)

Models that load in half the time, a window that starts at once and does not
freeze, experts that no longer go round in circles, fourteen more runtimes to
choose from, and the terminal brought up to the app.

- **A model split over several cards loads to all of them at once.** They were
  filled one after another. gpt-oss 20B over two cards comes off a cold disk in
  5.5 seconds instead of 11.7, and a small model that was read before is there
  in a quarter of a second. A card on a single PCIe lane still takes as long as
  its lane needs.
- **The expert in the box loads while you type.** Its first word came 0.2
  seconds after Enter in our test, with a model that fits one card.
- **The first prompt is routed as fast as the next.** The delegator reads who
  the experts are when it has loaded, rather than when a prompt is waiting. On
  a processor that wait was 2.9 seconds, and is 0.3 to 0.6 now.
- **Crucible starts in about half a second.** Asking every card what it has free
  held the first window for two seconds. The window is drawn first now, and the
  cards answer behind it. Looking for a missing part to download happens behind
  it too.
- **The window lets go of what it was told once it has it.** It kept every
  answer the program gave it, each list, file and line of a terminal, for as
  long as it was open. An app made in Crucible did too.
- **Memory goes back when a model does, on Linux.** Every load left some sixty
  megabytes behind. Ten minutes of going from one expert to another had Crucible
  at 3.7 GB, and the same test holds steady at under one now.
- **Nothing you press holds the window still.** Checking for updates stopped it
  for a second, every action of an expert in a folder of 59,000 files for up to
  47 ms, and opening a long chat for 158 ms. All of it happens elsewhere now, or
  a piece at a time.
- **A load no longer stops the window.** A model on the processor held it still
  for a tenth of a second as it came and again as it went, and one too large for
  its card for 0.7 seconds at a time. The longest wait for a frame is 22 ms now,
  and both load as fast as they did.
- **Drawing takes a fifth of the work it did.** The window filled a second
  surface behind the page on every frame, which nobody ever saw.
- **A prompt that was cut off is kept.** When Crucible is closed or stopped in
  the middle of one, the chat keeps what the expert had said and done, marked
  as interrupted, and the expert is told so when you go on.
- **What a reply is doing is never blank.** The line beside the expert's name
  went empty between one step and the next and once the answer began.
- **An expert starts with what it needs in front of it.** A prompt that asks for
  work opens with what is in the project's folder, and a small file the prompt
  names is read before the expert is asked. It cannot write over a file it has
  not looked at: it is shown the file first. An edit that did not go in comes
  back with the file it was meant for.
- **An expert going round in circles is stopped.** Undoing and redoing one
  edit, edits that keep failing, and the same lines written over and over are
  noticed, said, and in the end stopped. A small model once sent the same broken
  edit 38 times and then said it had been made.
- **What a small expert writes is read as it means it.** One in seven of the
  files LFM2 wrote were an edit under the wrong name, and went into the file
  with its `<<<<<<< SEARCH` markers. That is an edit now. So is one under
  git's own markers or with only the file's name over it. The line numbers an
  expert is shown stay out of what it writes back, and "EDIT: Added a note" is
  its answer rather than a call that fails. A page to draw is drawn whichever
  way its size and its picture are named, or with neither.
- **An edit that changes nothing is told so.** Small experts write the line they
  mean to change into both halves of an edit. They were told that the file had
  it already, took that for done, and said the bug was fixed. They are shown
  what the file still says now, and Gemma 4 then put it right in five of six
  test jobs.
- **An expert is not left to make up what it asked to see.** A small one can
  write out a file it has only just asked for, again and again until its time
  is up. It is stopped at the question and given the file.
- **A prompt is not over while a file it asked for is missing.** The expert is
  told which one, or that nothing was changed at all, before it may finish. One
  that keeps the work is reminded of the next step it named itself.
- **A poem, a guide or a letter is written once.** Asked for one, gpt-oss was
  sent back to check its files, wrote all of it again into one, and a line
  about that file took the place of the text you were reading.
- **flint's builds do not end with nothing done.** It put its own tags round the
  line that reads or writes a file, and none of those calls were run.
- **Two files in one reply are two files.** The second was written into the end
  of the first.
- **A new file goes where its path says.** One that an expert named by its whole
  path, like `/home/you/site/blog/index.html`, was taken for the file of that
  name at the top of the project, and written over it. A path that starts at the
  top of a disk that has no such place, like `/project/notes.txt`, is taken as
  one in the project. Git goes by what is written, so a clone to such a path is
  refused.
- **A provider that cannot be asked passes the prompt on** to the next best
  expert, and the reply says why. A prompt you sent to one expert by name stays
  with it.
- **Qwen 3.8, LFM2 and other models that cannot go back in what they have read
  keep their place.** After every step they read the whole conversation again.
  Llama 4 did so as well, past its first 8,192 tokens.
- **A reply ends where its model ends it.** A fine-tune with one family's chat
  template over another's vocabulary writes its end of turn out in letters.
  Nothing stopped there, and it went on to ask itself the next question.
- **A finished job ends with its answer.** An expert looks its work over once
  before a prompt ends, and that look could take the answer off the screen and
  leave "(stopped without answering)" in its place. gpt-oss did so in one of four
  test jobs. The answer stays where it is now, also when you stop that look or
  something goes wrong in it.
- **gpt-oss no longer gets lost in a call.** One slip in the first words of one
  left it nothing to write but junk, for minutes, until it was stopped. It is
  held to the format it writes from the first word on, and cannot write a call
  that breaks off.
- **gpt-oss's thinking stays out of its answer.** So does what it tells itself
  on the way, like "Just trust. Provide final answer.", which stood at the top
  of the answer. An answer that comes after it has lost its way is not lost.
- **Llama 3 answers whole.** With a project open its answer ended at the first
  brace, so one with code in it stopped there and nothing said so. It reaches
  for a tool only when it needs one now, where its own chat template told it to
  answer every question with a call. Llama 3.2 3B got 46 of 48 small jobs right
  in our test where it had got 33.
- **LFM2.5 uses its tools the way it was trained to.** LiquidAI's own files of
  the 1.2B and the 350M leave the calls a model made out of its chat, so it was
  told another way to work, one it was bad at. Of 240 small jobs and questions
  the 1.2B got 233 right in our test where it had got 184, and the 350M 154
  where it had got 81.
- **A question that needs no tool gets its answer.** A small model takes its
  tools for all it may talk about, and says to "Tell me a joke" that its
  functions are about files. It is asked again without them, and what it said
  first comes off. LFM2.5, the worst at that, is given its functions for work
  alone.
- **A file that is not there is not made up.** Asked for the password in a
  login.txt that did not exist, Llama 3.2 3B wrote one and answered from it, 7
  times in 16 in our test, and larger models did so now and then. An expert that
  is only asked about a file cannot make it, and says that it is not there.
- **A search looks where it is told to.** An expert that searched a folder, a
  path such as `./notes.txt` or two patterns at once, `*.js, *.css`, was always
  told that nothing matched, and believed it. It is told now when a file that it
  searched does not exist, too.
- **An expert knows its web search as one of its tools.** With Web search on it
  was told of a line to write besides, and its tool said too little of what it
  is for. Of 24 questions about today Qwen3 0.6B looked 24 up in our test where
  it had looked up 16.
- **An edit that would leave a file empty is not made.** Asked to look over the
  file it had just written, a small expert could edit its only line away, or
  put the word DONE there.
- **A call that a model writes a little wrong is still run.** Quotes it forgot to
  escape are read where there is one way to read them, and so is a call it
  spells out as plain text at the end of a reply. When a call cannot be run the
  reply says why, where it said that the expert stopped without answering.
- **Every model is asked in its own chat format.** With no project open, in the
  Bench and as the delegator, a model was asked in a format from a list inside
  llama.cpp. That list has none for Gemma 4, Muse Glimmer, Inkling 2, MiniMax,
  ERNIE 4.5 and many other new models, so they read a bare "user: Hello" and
  made the best of it. Their own templates write it now. In our test Gemma 4 E2B
  got 46 of 50 grade school math problems right where it had got 10, and
  Inkling 2 no longer goes on to write your next question. Bench results of
  these models from before are worth running again.
- **Thinking stays out of the answer for Seed, Command, Ministral, Kimi K3 and
  others** that mark it in a way of their own. With no project open it was shown
  as part of the answer, and in the Bench it was scored as one.
- **Effort and thinking reach every model on this machine** the way its own
  chat template asks for them, in a plain chat as well as with the tools.
- **The newest Claude models are known** by the levels of effort they take, the
  one they use when none is chosen, whether they can stop thinking, and how
  much they can read.
- **A model that will not load says why**, however llama.cpp puts it, and the
  next expert takes the prompt. It used to leave its seat loading for good.
- **Crucible says why its own Python does not start**, in Python's words. Every
  prompt failed with a line about JSON instead.
- **An answer that breaks off says so.** When a provider's connection dropped in
  the middle, half an answer passed for a whole one. The reply keeps what came
  and says why there is no more.
- **An answer that runs out of room says which setting to raise.** One that came
  to the end of its longest reply, or of the context, stopped in the middle with
  nothing said. One that only thought was sent to the longest reply when it was
  the context that was full.
- **A page longer than a reply may be is written in parts.** An expert whose page
  was cut off while it wrote it was told that its call was wrong, and sent the
  same page again until it gave up. It is told what happened now. When the third
  try is cut off as well, the reply says which setting to raise.
- **A prompt that does not fit the context is not answered by halves.** With no
  project open the model was given only the end of it, and answered that. It
  says how long the prompt is now, and what to raise.
- **A long chat goes on when its context is small.** What an expert's tools take
  was left out of the count, and a chat could come to where every prompt was
  refused. Now what was said first makes room, and does so for the work under
  way as well.
- **Numbers count for what they are.** Crucible has to estimate how long a prompt
  is for a provider, and it took tables, logs and lock files for a third to a
  half of their length. A chat full of them could be refused as too long.
- **A file made on Windows keeps its line ends** when an expert writes it again,
  as it did when an expert edited it.
- **What fits a card is asked of llama.cpp.** Where a model's file leaves open
  how much room it needs, llama.cpp plans the load without loading anything,
  which takes about 20 ms. Crucible used to guess, and could fill a card to the
  brim.
- **Every model takes less of its card.** Room was kept for output nobody asks
  for, and for cards the model was not on. gpt-oss 20B takes 325 MB less at 8K
  and 830 MB less at 128K, and the small ones 80 to 500 MB less.
- **A card that runs out in the middle of an answer ends that answer**, says
  so, and the next prompt works. It used to end Crucible.
- **A model sees pictures through its own projector**, and never through one
  that belongs to another model in the same folder.
- **"Ask again" goes to the expert you have picked.** With none picked, a prompt
  that you sent to one expert by name goes back to that expert, and not to the
  delegator.
- **Picking an expert leaves the API server's embeddings model loaded.**
- **Drop-downs, sliders and the Bench chart look like the rest of the app.** The
  drop-downs were the desktop's gray boxes, the training sliders were blue, and
  the chart's labels ran past the edge.
- **An expert's own settings in the config file always count.** One written there
  with a context of 8192, or any other value Crucible starts out with, was given
  what Settings, Generation had instead.
- **Create says a model's size the way people do**, 135M and 1.2B, where it had
  numbers like 0.134515008B.
- **The log says where the time went.** Each part of the start, each load with
  how much went to which card and how fast, and anything that held the window
  for more than 80 ms. The log of the run before is kept beside it.
- **A new llama.cpp comes to you as it comes out.** Its newest stable release
  is built for the latest Crucible every night, held to Crucible's own tests on
  Linux, macOS and Windows, and offered in Settings, Runtimes. Auto-update
  fetches it.
- **A new runtime is on trial until a model has answered on it.** If it takes
  Crucible down, the next start goes back to the one before and says so. Ones
  no longer used are deleted.
- **Fourteen more runtimes to choose from.** Settings, Runtimes has SmaLLM,
  llama.cpp's own server, KoboldCpp, llamafile, Ollama, mistral.rs,
  Transformers, vLLM, SGLang, LMDeploy, MAX, ExLlamaV3, LiteRT-LM and OpenVINO
  beside llama.cpp and MLX. Each has a version of its own and is installed,
  updated and deleted by itself.
  None of them waits for a new Crucible. One that does not run on your machine
  says what it needs.
- **You say what a model runs on.** One runtime runs every model of a format,
  and any expert can have another. Several of them compile for your card the
  first time they start, which takes a minute or two and is said while it goes
  on.
- **Models from Hugging Face run as they are.** A folder of Safetensors runs on
  mistral.rs, Transformers, vLLM, SGLang, LMDeploy or MAX, and an EXL3 model on
  ExLlamaV3, with nothing to convert first. Google's LiteRT files run on
  LiteRT-LM, and Intel's OpenVINO models on Intel graphics or any processor.
- **Experts call their tools the way their model was trained to on every
  runtime**, MLX too, as they did on llama.cpp. So do programs that ask
  Crucible's API server. A model or a runtime that has no way of its own is told
  what to write instead.
- **The Models tab finds Safetensors, EXL3, LiteRT and OpenVINO models**, beside
  GGUF and MLX. A model's smaller versions, like FP8, AWQ and GPTQ, are
  repositories of their own on Hugging Face and are listed with it here. So is
  every size of an EXL3 model. Each says whether it fits your cards and what it
  still takes to run it.
- **A provider's speed counts the thinking it keeps to itself.** OpenAI's
  reasoning models count what they thought and do not show it, and looked many
  times faster than they are.
- **A model goes to a runtime that reads it.** Not every one reads weights that
  were made smaller by AWQ, GPTQ or bitsandbytes. Some refuse them, and one
  answers in nonsense. Crucible knows which do, offers an expert only those,
  and names what a model needs when none of them is installed.
- **`cruciblecli` does what the app does.** Every page of Settings, Create with
  its recipes, Bench with its board and charts, files, git and a preview.
  `/shelf` lists what the experts made in a chat, to read there or to download.
- **The terminal says who has your prompt and what they are doing**, above the
  reply and from the moment it is sent. A command shows its last lines while it
  runs. The turn says when it was interrupted.
- **`/expert` loads the one you pick right away**, and it goes on loading while
  you type. `/effort` offers the levels its model takes.
- **The terminal reads well on any background**, and on a slow line. A reply is
  sent as what it adds, where every new word used to send all of it again.
- **The terminal's download carries the license notices** of what it is built
  from.

## 1.7.1 (2026-11-29)

What a reply is doing, beside the expert's name from the moment it is sent,
and a round of fixes from a review of 1.7.0.

- **What a reply is doing is said beside the expert's name**, with its ring:
  choosing an expert, loading, reading the prompt and how far through,
  thinking, the file it is writing, a command. It starts the moment the
  prompt is sent rather than after the expert has loaded, and stays in view
  at the top of a long reply. It goes when each step is over, so a command
  that failed no longer leaves "Running" there until the reply ends. The
  file's last lines or a command's output arrive under the reply.
- **A model loading says so in orange** in the top bar, with its ring, for a
  load chosen from the box as well as one for a reply.
- **The thinking fold is its arrow**, without the word beside it.
- **The name over a reply is just the name.** How sure the delegator was, and
  a prompt sent to one expert, are in its tooltip.
- **An expert picked in the box loads once.** Its first prompt loaded it
  again, with no ring and no word about it, because the box asked for less
  room than a prompt does. A pick made as Crucible starts can no longer crash
  it, and a newer pick stops the delegator coming back after a prompt to take
  the expert's room. The model the API server answers with stays loaded
  unless the expert needs its room, and an expert whose file is gone says so
  and unloads nothing.
- **Effort offers what each model really takes.** Levels a template writes
  alike are one, and its own default is Medium, so DeepSeek V4 Flash offers
  Medium, High and Max. A model that thinks only when asked, like gpt-5.1, is
  sent an effort only with Thinking on. MLX models are told the effort and the
  switch through their template, and a model that always thinks at its
  provider, like Qwen 3 at Together, says so instead of offering a switch that
  does nothing. Thinking off now holds for every local model that can switch
  it, with tools or without.
- **A provider that did not answer is asked again.** What a provider says its
  models take is kept only from a real answer, so a rate limit or a missing
  key no longer leaves a model without its levels, or a Claude without its
  thinking settings, for the rest of the session. A new key asks again.
- **Stop no longer spoils the next answer.** A model with a sliding window
  cache, like Gemma 3, stopped partway through a long prompt could read the
  next one onto a cache with a hole in it. It reads on only from a whole cache
  now, and otherwise from its checkpoint or from the start. A Stop between two
  steps of reading keeps what was read.
- **A model that attends both ways reads a long prompt.** One whose file says
  its attention is not causal ended Crucible on any prompt past 512 tokens.
- **The window holds less.** It keeps a few numbers for each turn it sent
  instead of a copy, a page that lost a turn is sent every turn whole, a turn
  of hundreds of actions is not drawn again on every push, and a long file
  being written costs only its last lines.
- **The terminal is safer.** A paste types only its text, line breaks and
  tabs, so it can no longer end a bracketed paste early and run the rest as
  typed. Nothing a program prints can hold the page up or grow it without
  end. A page loaded again plays what was printed without answering its old
  questions into the shell. Ctrl and a letter work on any keyboard, Russian
  and Greek included, vim takes the mouse past column 95, and a shell opened
  as the window closes is ended too.
- **Saving a build no longer holds it in memory.** It goes into the .zip a
  piece at a time, with its empty folders and its files' times to the second.
  A save that fails says so and leaves nothing half written, and Save as over
  a file replaces it only once the copy is whole.
- **The shelf shows only what is in the project**, a link in it included, and
  a PDF whose words could not be read can be tried again.
- **An effort of "none"** in a config written by hand reads as Thinking off.

## 1.7.0 (2026-11-25)

A real terminal on the shelf, what is on it viewed in place, replies that say
what they are doing, and effort and thinking that follow each model.

- **A real terminal.** The shelf's new Terminal tab runs your own shell in the
  project on a pseudo-terminal, so prompts, colors, line editing, pagers and
  full-screen programs like vim and top work as they do in any terminal. Open
  as many as you like, each in a tab. Code's Terminal button shows the same
  shells under the editor. Ctrl+Shift+C copies, or Ctrl+C with text chosen,
  and Ctrl+V pastes (Cmd on a Mac).
- **View what is on the shelf.** View, or a click on a card's name, opens it on
  the shelf. A PDF opens in the window's own reader, with Text beside it for
  its words. Pictures, recordings and films play in place, a document shows
  its words, Markdown is set, a CSV is a table, and an archive lists what is
  in it.
- **Save as, and the build as a zip.** Every card has Download, into your
  Downloads folder, and Save as, which asks where with your system's own
  dialog. The build has both too, and goes as one .zip with its folders and
  file permissions, leaving out version control and dependencies.
- **Replies say what they are doing.** Under a reply still arriving, with a
  turning ring and the time it has taken: reading the prompt and how far
  through, thinking, the file a tool call is writing with its size and its
  last lines as they arrive, a command with what it prints as it prints it, a
  search. A script making a PDF no longer sits there for a minute.
- **Choosing an expert sends the delegator away.** The model you pick in the
  box loads at once, the delegator and other experts in its room are unloaded,
  and a pinned prompt shows the expert from its first moment. Picking
  Delegator brings it back.
- **Effort follows the model.** The effort menu offers exactly the levels the
  chosen expert takes, and hides for one with none: Claude's from Anthropic's
  model list, a local model's from its own chat template, the rest from what
  each provider accepts and what it has refused. With the Delegator it is the
  effort every expert gets, each at its nearest level, and Default says what
  that is.
- **A Thinking switch** under the box for a model that can think or not, kept
  per expert. A model that always thinks says so. Each is told in its own
  words: Claude's thinking settings, Qwen's and Inkling's templates, DeepSeek,
  OpenRouter and servers on your network.
- **Faster.** A round cut short, by Stop, by thinking that ran too long or by
  a loop, no longer makes the next one read the whole conversation again: it
  reads on from where the cut left it, or for a model like Qwen 3.8 with a
  state of its own, from near the end of the prompt. On a long conversation
  that was tens of seconds each time. A long prompt is read in larger steps,
  as llama-server reads it, and tokenized once instead of twice. The window
  is sent only what a streaming reply adds, not the whole reply each time,
  and the files a turn wrote are drawn once instead of on every token.
- **llama.cpp b12721** is built in, the version 1.6.0 could already update to.

## 1.6.0 (2026-11-25)

Runtimes that update on their own, without a new Crucible.

- **A newer llama.cpp without a new Crucible.** Settings, Runtimes lists the
  llama.cpp versions published for this Crucible. Install fetches one with its
  CPU, CUDA, Vulkan or Metal backends, Use restarts on it, and Delete takes an
  old one away. The one Crucible came with is always there to go back to. A
  version without a backend you use, say no CUDA yet, says so on its row.
- **Auto-update**, on by default, checks once a day and fetches the newest,
  which runs from the next start, the way LM Studio keeps its runtimes
  current. It waits for a version that has every backend you use. MLX's
  packages, on Apple silicon, are kept up to date the same way, with an Update
  button of their own. Check asks now.
- **Crucible is a runtime.** A small launcher loads the program built with
  one llama.cpp, so a new model that needs a newer llama.cpp arrives as a
  runtime instead of a Crucible release. Each llama.cpp keeps its own
  backends, and the ones you have move into their folder the first time.
- **The thinking fold opens before the thinking starts.** It shows three dots
  until the model's reasoning begins, and the delegator's loading ring turns
  while it chooses.
- **The side menu starts at the top** again.
- `crucible --version` says which llama.cpp it runs on.

## 1.5.0 (2026-11-25)

The shelf, who is working above every reply, and Inkling 2 Mini across
several graphics cards.

- **The shelf keeps what the experts make.** Everything a chat produces is
  listed on the shelf, newest first, and stays there with the chat. Its code is
  one Build: Enter build opens Code, Source and Preview, and Back to shelf
  returns to the list. Every document, picture, recording or archive has
  Download, which saves it to your Downloads folder, and Delete. Files a
  command made count too, so a PDF written by a script is there. Things leave
  the shelf only when you delete them or the chat.
- **Who is working is said above the reply.** In orange: Delegator while it
  chooses, then the expert it chose, with the loading ring beside the name
  while that model loads. Once the expert is working, "thinking" in gray
  replaces the dots.
- **A quieter side menu.** The delegator and expert lists are gone from it, and
  so is the line above Local. A delegator that will not load says so on the
  Delegator picker under the box.
- **Experts can be edited after they are made.** Edit on each one in Settings,
  Experts changes its name, tag, description, keywords and examples. Its chats
  stay with it. The same is in the terminal's settings.
- **Clear trusted folders** in Settings, About, and in the terminal's. Each
  folder is asked about again the next time it is opened.
- **Inkling 2 Mini runs across several graphics cards.** Its repeated layers
  use weights on one card and keep their cache on another, and llama.cpp took
  that for a card that cannot do flash attention and turned it off. Without
  it, 32K of context asked for tens of gigabytes. Crucible now asks for flash
  attention outright for models like it. And a context grown past a seat's own
  for a turn's work falls back to the seat's own when it cannot be made,
  instead of failing.
- **A small window stays put while a model loads.** The page grew past the
  window's edge to fit the loading status, and took everything on its right
  with it.
- **Faster releases.** Files already checked on one branch are not checked
  again on another, and the runtimes start building as soon as llama.cpp
  moves.

## 1.1.1 (2026-11-24)

Inkling 2 Mini, and an install you can watch.

- **Inkling 2 Mini runs.** llama.cpp moved to b12701, which runs
  `inkling2_loop` models with their vision projector and their tool calls.
  Crucible was telling people its llama.cpp could not run one yet.
- **Models that loop over their layers are planned right.** Inkling 2 Mini runs
  twelve of its layers three times, and every pass keeps a cache of its own.
  The plan for which layers go on which graphics card now counts every pass,
  the way llama.cpp lays them out, instead of only the layers in the file.
- **The installer shows everything it does.** A heading for each part, and
  under it every line: what it found, each download with its size and where it
  comes from, what the package manager, git and CMake print, and every package
  of the fine-tuner. One bar sits under all of it for the whole install, and
  the questions it asks are the same. Python, the runtimes and the fine-tuner
  used to take the bar down and draw progress of their own. They run under the
  one bar now, on Linux, macOS and Windows.
- **A runtime's download says how far along it is**, and names the file, its
  size and the site it comes from, in Settings and in the terminal. So does
  each of NVIDIA's libraries for the CUDA runtime.
- `crucible --install-runtimes`, `--install-python` and `--install-trainer`
  write plain lines when their output goes to a file or another program, one
  for each step and each download, instead of redrawing one line in place.

## 1.1.0 (2026-11-23)

Getting the normal chat to finish real work, making the program faster, and
bringing the terminal back.

- **Crucible in the terminal.** `cruciblecli` is a new program, written in Rust,
  that does everything the app does with no window. Type it in any folder and
  it opens there. A box at the bottom, what it is doing in one line right above
  it, the expert that has the prompt right below it, code changes as diffs and
  commands with their output. `/settings` has every page the app has, `/models`
  searches Hugging Face and downloads, and `/effort`, `/expert`, `/resume`,
  `/files`, `/git`, `/preview`, `/create`, `/bench` and the rest are a slash
  away. The thinking appears in the readout among the work, collapsed until you
  type `/showthinking`. It is a separate one-line download, and shares its
  settings, models and chats with the app.
- **The app and the terminal can be open together.** Each picks up what the
  other saves, and a setting changed in one is no longer undone when the other
  saves.
- **The load percentage stays up.** Changing a setting during a load took it
  off for good, and the delegator sat near 100% while it was really choosing
  an expert, which it now says it is doing.
- **The shelf.** Code, Source and Preview are in a panel on the right of the
  chat, which stays where it is, so you can read or try what an expert made
  while you talk to it. It starts collapsed, says Nothing when it has nothing
  to show, and expands by itself on the first file a prompt writes, a web page
  as the page. Drag its edge to resize it and press the edge twice to put it
  back in the middle. In a window too narrow for both, it takes the area and
  has a Chat tab.
- **Everything from the right-hand menu is in the left one now**, under the
  experts: recent chats, History, projects, and the local and frontier models
  at its foot.
- **Both side menus collapse all the way**, with their buttons in the top bar,
  and only the Chat window has them. Create, Models, Bench, History and
  Settings get the whole window. What the program last said is in the top bar
  now, which takes the empty row off the top of the menus.
- **Each model calls tools in the format it was trained on.** Local models
  with a tool template no longer have to imitate Crucible's own commands,
  which they kept falling out of partway through a job. Providers and models
  without a template work as before.
- **An edit can say which of two identical places it means.** Told the lines
  they are on, a model picks one, where it used to go round reading the file
  again.
- **Scrolling is smooth on NVIDIA.** The window draws on the graphics card
  again from driver 620 on Wayland, and starts itself again without it if the
  desktop refuses. On a 4K display at 150% that took scrolling from 31 frames
  a second to the display's limit, on less than half the processor.
- **A reply streaming in stays smooth beside a long file.** Drawing it no
  longer measures the file again.
- **Models come back from memory.** Dedicated VRAM only no longer reads every
  model from the disk each time, so a 5.4 GB model that took 5.5 s to reload
  takes 0.6 s. The copy is in the system's file cache, which gives the memory
  back whenever something else wants it.
- **A message no longer reloads the expert.** The delegator can use the
  processor when the cards are full, instead of pushing the expert out to
  decide who answers.
- **Each step reads only what is new.** The prompt is kept in the same order
  from step to step, so a long job rereads a fraction of it.
- **An expert that cannot load passes the prompt to the next best one**, and
  a prompt that asked for work is checked before it ends.
- **Experts hand off mid-prompt with models that reason.** The question of what
  comes next used to run out of room while the model was still thinking, so no
  step ever reached the delegator. It is answered at once now.
- **A model that thinks too long is stopped and told to act.** GPT OSS once
  spent over two minutes on one step before reading a file it had already read.
- **A web page's script is not taken for broken.** Run under node it fails on
  `document`, and models rewrote working code to make that go away. They are
  told what the error means.
- **One summary at the end.** When the last check finds more to do, the early
  "all done" comes off the reply, and an expert that took over no longer copies
  the last one's tool calls into its answer.
- **A chat opened again shows what each turn did**, its edits and commands as
  well as its reply.
- **A write that changes nothing is not put to you for approval.**
- **One mistake in the page no longer blanks the window.** It says so in the
  side menu and carries on. Scrolling a conversation just as it got shorter
  was one way to reach that screen.
- **Folding the side menu leaves the chat its full width.**
- **Bold around code and numbered lists draw properly.** A bold phrase with
  code in it showed its stars, and every numbered item said 1.
- **Replies no longer carry a model's working notes**, and the thinking from
  each step of a job is its own paragraph.

## 1.0.1 (2026-11-17)

Small fixes found taking the README's pictures for 1.0.0.

- **A tool call in square brackets runs.** LFM2.5 wrote "[EDIT: style.css]"
  above its edit, and the call itself became the answer.
- **A call written after a sentence is pointed out.** "Here it is. WRITE:
  style.css" with the file after it is not run, since prose can name a
  command, but the expert is told to start a line with it, where the turn
  used to end on the raw call.
- **Settings, Server shows the certificate's file from your home folder**,
  as the runtimes' folder is shown. Copy still takes the whole path.
- **"not trusted: choose a folder to work in" leaves the side menu** once a
  folder is chosen and opened.
- **Nothing describes Crucible as building with agents any more**, in its
  desktop entry or its build files.

## 1.0.0 (2026-11-17)

The first release since 0.9.9. The update check and the website move to it. It
holds the four pre-releases below and this round's work.

- **Ask for anything, and it is worked until it is done.** A message is no
  longer decided into an answer or a build. The expert it is routed to works
  with the tools, an action at a time, until it writes the answer, up to 60
  actions a prompt (Actions per prompt in Settings, Tools). When the next
  step needs another kind of expertise, the expert says so, or the delegator,
  asked out of sight after each new piece of work, finds a better fit, and
  that expert carries on in the same conversation. Asked for a page and a
  README explaining it, flint wrote the page and GPT OSS the README.
- **Build mode is gone**, with its plans, its agents, the seats builds made
  and the Build settings page. History lists conversations. A config or a
  conversation from before opens as it did, a seat a build made stays an
  expert, and old build records stay on disk.
- **The guards builds had now watch every prompt.** A call made again with
  nothing changed is not run, a run of actions going round is told so, a near
  miss of a call is told what was wrong, and a reply that starts repeating
  itself is stopped. An answer right after a failed action is asked once to
  face it, and a path written from the top of the disk is told how to write
  it relative to the project.
- **A file is written whole.** A README with a code block of its own was cut
  off where the block opened. A file whose last fence was left off, as GPT OSS
  leaves it, is written to its end, and a write the length limit cut short is
  not written at all: the expert is asked for it again, in parts.
- **Settings, About has a Pre-releases box.** Ticked, the check and Update now
  take the newest pre-release or beta. Pre-releases are ordered as semantic
  versioning orders them, and a copy built from source is handed the install
  of the tag found rather than of main.
- **HTTPS certificates keep up.** A certificate replaced in place, as a renewed
  Let's Encrypt one is, is served within seconds and nobody is dropped.
  Crucible's own is made again when the machine moves to another network,
  keeping its key, and New beside its SHA-256 makes a new one.
- **The server honors reasoning effort "none"** on a model whose template
  always opens a thinking block (LFM2.5 2.6B), and an answer after thinking
  starts at its first word. A settings save as Crucible closes no longer
  starts the server again.
- **A model partly on the processor puts more layers on the cards.** Each
  card's buffers are measured on their own. flint fits 45 of its 49 layers on
  three cards, where it fit 44, and the desktop's card no longer costs a layer.
- **The preview and History keep to the project open**, and Get it seats a
  Qwen3 4B the folder already holds.
- **A page that saves and reloads in one click keeps everything it saved.** A
  made app on Windows could lose its sessionStorage.
- **A reopened chat still says how much went in.**
- **The Bench's first fetch takes under three minutes** rather than four and a
  half, and its count moves.
- **Renders at the same moment no longer collide.** Each browser run has a
  profile folder of its own.
- **CI checks the server on real chat templates** that refuse a conversation,
  cannot be read, or always think, on Linux, macOS and Windows.

## 1.0.0-pre.4 (2026-11-11)

A fourth pre-release before 1.0.0, marked as one on GitHub: the update check
and the website stay on 0.9.9.

- **An MLX model can be the delegator on a Mac.** It routes each message to
  an expert and decides whether to answer or build, as a GGUF does. The
  delegator scores rather than writes, and MLX's server only writes, so an
  MLX delegator runs in a helper of its own on mlx-lm, which weighs each
  expert's name after the prompt and keeps the instructions read between
  questions. Its memory is made room for as an MLX expert's is, and the
  delegator's menu offers MLX models wherever MLX runs.
- **CI runs MLX on a Mac.** The helper's tests run against a small real
  model there, where MLX has the GPU, and crucible-routebench can measure an
  MLX delegator beside the same model as a GGUF.

## 1.0.0-pre.3 (2026-11-11)

The last of three pre-releases before 1.0.0, marked as one on GitHub: the
update check and the website stay on 0.9.9.

- **The server speaks HTTPS when asked.** Settings, Server takes a
  certificate and its key, or makes one for this machine and keeps it, so a
  client told to trust it once goes on trusting it. Its SHA-256 is shown to
  check it by, and the addresses say https://. Mbed TLS is compiled in, so
  the installers carry nothing new, where pre.2 left HTTPS to a reverse proxy.
- **A required tool call comes back alone.** When a request says a tool must
  be called, the reply is the call with no content, as OpenAI sends it, where
  LFM2 wrote words before it. A call that never comes gives the words back.
- **A chat template that refuses a conversation says why.** A plain chat it
  refuses is still answered, the chat's way. Tools or a JSON answer, which
  need the template, are refused with the template's own reason rather than
  its source.
- **Closing Crucible while the server or Bench is answering is safe.** The
  model was freed under them, which could crash on the way out, and an answer
  cut short that way now goes out as a failure rather than a whole answer.
- **A build on an LFM2 model writes its files.** LFM2 writes its calls as
  `[WRITE(path=..., content=...)]`, which were taken for talk.
- **gpt-oss reads its earlier answers the way its own template writes
  them**, on the final channel, in a chat past its first turn. llama.cpp's
  built-in format left them on no channel, ended with the token that ends a
  reply being written.
- **Two cards of the same model are two cards.** A second identical GPU was
  taken for the first seen twice and left out of every split.
- **A Mac counts its cached files as available memory**, as Activity Monitor
  does. A Mac up a while let models go, or refused them, that fit.
- **A message about your code is not taken for a build.** "Change the port in
  server.js", "Code in main.py crashes" and "Design of the landing page looks
  off" are answered.
- **A page previewed by its address cannot overwrite a project page's saved
  data**, and More in Preview's Tune panel takes its click again.
- **Every push builds and opens the three installers**, so a broken one is
  found before a release rather than as it goes out, and a release publishes
  those of its commit in minutes. CI also loads a real model, swaps it and
  lets it go on Linux, macOS and Windows, and reloads a made app in its own
  window there.

## 1.0.0-pre.2 (2026-11-11)

The second of three pre-releases before 1.0.0, marked as one on GitHub: the
update check and the website stay on 0.9.9.

- **The server takes tools, pictures, JSON and embeddings.** Tool calls go
  through the model's own chat template and stream as OpenAI's do. Pictures
  come as data: URLs, response_format holds an answer to JSON or to a schema,
  and /v1/embeddings answers. It listens on IPv6 as well, the delegator
  answers in a context of its own, as long as a client's conversation, and a
  provider's model can be served, to other computers only with a key. HTTPS
  is left to a reverse proxy in front of it, since it would mean carrying a
  TLS library in every installer.
- **A build sends its tasks to the right expert.** A task is routed on the
  experts' descriptions, where their example questions pulled styling work
  towards Writing. Of 31 test tasks, LFM2.5 1.2B now sends 27 where they
  belong (19 before), LFM2.5 2.6B 27 (22) and gpt-oss 30 (29). Questions are
  routed as before.
- **A better delegator, suggested.** Where the cards hold it, Settings,
  General suggests Qwen3 4B in place of LFM2.5, and Get one fetches it: it
  routed all 54 of the nine-expert test and 29 of the 31 tasks, in a fifth of
  a second.
- **A made app reloads on Windows and macOS** as it does on Linux, with what
  its storage held.
- **Dedicated VRAM only** loads models mapped on Windows and macOS, as every
  other load there: llama.cpp reads past the page cache only on Linux.
- **The delegator makes room beside an MLX model nobody is using**, which is
  stopped when the two would not fit, as an idle expert is let go.
- **A card's own picture** may be up to a megabyte, so the mascots drawn for
  cards show.
- **Faster checks on Windows**: the build that runs the tests keeps a compiler
  cache, four minutes where it was thirteen.

## 1.0.0-pre.1 (2026-11-10)

The first of three pre-releases before 1.0.0. It is marked as a pre-release
on GitHub, so the update check and the website stay on 0.9.9 until 1.0.0 is
out, and it installs from its release page like any other.

- **Releases in minutes rather than hours.** One run now checks, builds the
  installers and publishes, and publishes only if all of it passes: about 13
  minutes from the tag, where 0.9.9 took an hour and a half of builds after
  half an hour of checks. The prebuilt runtimes are taken from the release
  before when they would be built from the same llama.cpp the same way (each
  release carries a note of how its runtimes were built), which was an hour
  of CUDA on every release. The Mac's checks went from 25 minutes to 4: a
  helper the tests start looked up the machine's name, which waits 36 seconds
  on those test machines, for each of 30 tests. Windows compiles its common
  headers once (MSVC only), and installing from source there no longer builds
  tests it never runs.
- **Preview pages keep what they save across a restart.** A page's
  localStorage and its data are kept in Crucible's own files, so they are
  there when Crucible starts again. sessionStorage still ends with the page.
- **A made app reloads on Linux** instead of going blank, with what its
  storage held.
- **Bench vs base finds the base from the recipe.** A condensed copy is
  benched against the file it was made from, and a fine-tune against the GGUF
  of its base model that was downloaded, with file names only as a last
  resort. A base that is not in the folder offers Get base.
- **Models shows a repository's own picture** when its card names one on
  Hugging Face, and the owner's logo otherwise.
- **Windows fills the fastest card first.** Each card's PCIe link is read
  from its device properties, as on Linux, and the card drawing the desktop
  keeps room for it.
- **Faster cold loads on a Mac** (macOS 15.4 and later): a model not yet in
  memory is read by several readers beside its load.
- **A picture is read whole.** Models that read a picture in both directions
  (Gemma 3 and 4) are held to pictures that fit one batch, and Gemma 3 below
  a Batch of 256 says to raise it, where a picture used to be read in halves.
  A vision model's projector is placed by what it takes, measured, rather than
  by a guess.
- **A chat turn that runs out of tool rounds answers** from what it found,
  and so does one that asks for the same thing twice. A small model could
  call tools until the turn ended with no answer at all.
- **The Bench gives the same answers run after run.** How many questions run
  at once moves in steps (one, two, four, then eights), so a little memory
  taken by something else no longer changes the answers. Measured, 32 at once
  stays the most.
- **Gemma 4's thinking goes in the thinking fold,** and the empty marker its
  replies began with is gone.

## 0.9.9 (2026-11-06)

Faster across the board and steadier, measured on a machine with three cards
(an RTX 4070 on sixteen lanes, an RTX 5060 Ti and an RTX 3060 on one lane
each).

- **Models stay loaded while they fit.** A follow-up question to the same
  expert loads nothing, where it loaded the expert again (1.3 s to the first
  token instead of 9.6). Going back and forth between experts that fit side
  by side loads neither again, and when one has to go, it is the one asked
  for longest ago. The delegator stays beside the expert, or routes from the
  processor in a few seconds when a large expert fills the cards. Five routed
  prompts from a cold start took 160 s instead of 428.
- **Cold loads are about twice as fast.** A large model is read straight
  from the disk to the cards, its reading and its upload at once, and a
  smaller one is read by several readers into the cache (Qwen3.8-27B 35 s
  instead of 73, flint 40 instead of 78, the delegator 8 instead of 13).
  Planning a load is remembered, so loading a model again plans in
  milliseconds. On Linux, cards are filled fastest link first, in Priority
  and in Auto where the links differ, and the card drawing the desktop keeps
  room for it.
- **The Bench asks many questions at once.** LFM2.5-1.2B's Quick run took under
  3 minutes on a 5060 Ti instead of 13, each question still decoded greedily on
  its own, and two runs give the same answers. The wording of an answer can
  differ from a run made one at a time, as it does between machines. Checking
  and code tests run alongside, each benchmark is kept the moment it
  finishes, and the effort chosen now reaches gpt-oss.
- **Fine-tuning is three to four times faster**, and a whole run from Start
  to a tested GGUF about twice as fast: each batch is padded only to its
  longest record, the card is measured for how many records fit at once,
  layers are recomputed only when memory needs it, and no second Python is
  started to check the environment. A new recipe learns at 1e-4 rather than
  1e-5, which scored better on the held-out tenth at every size tried.
- **A fine-tune ends at a GGUF on every machine.** Where the runtime was
  downloaded rather than built, the converter was missing and a fine-tune
  ended at a folder of safetensors Crucible could not load. The converter now
  comes with Crucible.
- **A long conversation opens at once.** Its newest turns are drawn first
  and older ones as you scroll up (300 turns in 0.2 s instead of 2.2), a
  reply streams a block at a time, typing keeps up beside a long chat, and
  builds and the Models and Bench lists redraw only what changed. The first
  prompt no longer waits for Python to start.
- **The delegator on a Mac.** Its menu lists MLX models, which cannot route,
  and with no GGUF in the folder, Get one fetches a small delegator and sets
  it. A models folder macOS keeps Crucible out of now says so instead of
  looking empty.
- **Steadier.** An orchestrator that quits mid-reply no longer leaves the
  reply running or confuses the next one. A Gemma picture with a large
  Batch, a model with no vocabulary, a video sent as a picture and a
  conversation whose pictures outgrow the context no longer crash or stall:
  the oldest pictures are left out instead. crash.log says why llama.cpp
  stopped, and the log no longer loses lines.
- **Always keep loaded** is the delegator's setting, which now keeps it even
  when an expert needs the room.

## 0.9.8 (2026-10-27)

A hotfix. (0.9.7 was tagged and withdrawn before it was released; this is it,
with the server's address added.)

- **A vision model no longer crashes Crucible at 100%.** Its projector, the
  file that lets it read pictures, went on the first card whatever was on
  it, and on a full one llama.cpp ended the whole program. Qwen3.8-27B split
  across three cards did it every time, and flint after other models had
  been loaded. The projector now goes on the card with the most room, or,
  when no card has room for it, on the processor, where pictures are read
  more slowly.
- **The server says where another computer reaches it.** Settings, Server
  shows this machine's IP and the port (`192.168.1.20:8338`, say) to type
  into another program, ready to copy, and marked off until Serve on the
  local network is on.

## 0.9.6 (2026-10-26)

One view for asking and building, a model served on your network, and a
Bench that opens on everybody's results.

- **Ask or build, in one box.** Build is no longer a tab. A question is
  answered, and a request for software (an app, a site, a tool) becomes a
  build, decided by the delegator from the message's words. The build's plan,
  agents and check are a turn of the conversation, which remembers what was
  built, so "now add dark mode" knows the project. Code, Source and Preview
  open above the conversation once there are files. Ctrl+1 to 4 open Chat,
  Create, Models and Bench.
- **Serve a model on your network**, the way LM Studio does. In
  **Settings → Server**, turn it on, pick the delegator or any model here,
  the port (8338), this machine or the local network, and an optional API
  key. It speaks the OpenAI API (the models list, chat completions streamed
  or whole, and completions), shows the addresses to point a client at, and
  lists the last requests. Chats and builds keep working beside it, and a
  request waits its turn.
- **The Bench opens on the public board.** The best models on it come
  first, each with its maker's logo and a Download that opens it in Models,
  then the spider chart with the top three, then every result, the board's
  and yours, searchable. **Add benchmark** in the corner is where a run is set
  up, and where it is posted from.
- **Bench vs base.** A fine-tune, or a condensed copy, is benched against
  the model it came from, and the two land on the chart side by side. Results
  of models made here say Not public, since the board takes only files that
  are on Hugging Face.
- **Logos in Models.** Each search result shows its maker's logo, the
  original maker's for a repack, fetched from Hugging Face while you search
  and kept on disk.
- **History is in the right-hand panel**, under the recent chats, with the
  panel kept beside it.
- **A reply that goes in circles is stopped.** A model decoding greedily
  that starts saying the same lines over never stops, so the Bench ends such
  a reply, counts it as cut off and marks it looped. gpt-oss-20b's IFEval went
  from hours to minutes with the same score. An empty IFEval answer no longer
  passes instructions like "no commas".
- **Build tasks find their expert more often.** A task is routed on what it
  needs and its title rather than its whole description, which pulled
  programming tasks towards Writing. With LFM2.5 as the delegator, 19 of 31
  test tasks go where they should, up from 16 (18 from 12 with no examples on
  Programming); gpt-oss-20b holds at 30. The test tasks are in `tools/routes/`.
- **A model larger than the card runs partly on the processor.** With
  "Keep every layer on the GPU" off, as many layers as a dry run says fit go
  on the cards and the rest on the processor. Before, such a model failed to
  load, though Models had said it would run.
- **Room for builds.** A build's agents get the context the cards can hold,
  up to 32K where they had 8K, and an expert a build adds goes on a model
  that fits the cards in view, and says so, instead of failing its task.
- **Providers.** A refusal shows as one, from Anthropic or an OpenAI-style
  API, and a build fails only that task. Claude's server-side fallback is
  asked for under its current name, and noted when it answers. Gemini is sent
  what Google documents. Context sizes are checked again against each
  provider's documentation.
- **Pages that save** with localStorage work in the preview, and in an app
  made from them.
- **Files copied in a file manager** paste as files on Linux, the way a drop
  attaches them.
- **Steadier runtimes.** A runtime installed while a model loads waits for
  the load to finish, and the delegator checks that it fits beside an MLX
  model in use.

## 0.9.5 (2026-10-26)

Benchmarks with a public board, a model condensed to fit, and an editor in
Build.

- **The Bench tab** runs local models through nine benchmarks in seven
  skills: MMLU-Pro (knowledge), ARC-Challenge (reasoning), GSM8K and MATH-500
  (math), HumanEval and MBPP (code), IFEval (instructions), HellaSwag
  (commonsense) and TruthfulQA (truthfulness). Quick asks 50 items of each,
  Standard 200, Full every one. Every Crucible picks the same items and asks
  them the same way, with greedy decoding, so a score from one machine stands
  beside a score from another. The rows come from Hugging Face's datasets
  server and are kept. Ctrl+6.
- **A spider chart** compares up to three results, with the numbers under
  it. A result opens to each benchmark with its 95% margin, and to the
  answers that were wrong and what was read from them.
- **The public board**, [mattsaund/crucible-bench](https://github.com/mattsaund/crucible-bench).
  Post sends a result as a GitHub issue from your account (with `gh` signed
  in; otherwise GitHub opens with it filled in), and an Action checks it and
  adds it to `board.json`, which the tab shows beside your own results. What
  is posted is the model file's name, size and SHA-256, the counts, the
  settings and the cards, and the dialog shows exactly that first.
- **Condense a model** from Create: a Q8 that does not fit becomes a Q6, Q5,
  Q4, Q3 or Q2 that does. Every size is measured first, with a dry run of
  llama.cpp's quantizer that takes under a second, marked by how it fits,
  and offered only when it really comes out smaller. The copy is tested and
  kept like a fine-tune, under the next free name when its own is taken. A
  fine-tune's GGUF is quantized by the same code, so the trainer no longer
  needs a llama-quantize beside it.
- **The smallest sizes**, IQ3_XXS down to IQ1_S, for the model that only
  fits at two bits. Crucible runs it over a page of WikiText first, on the
  cards, to learn which of its weights matter most, the way llama.cpp's
  imatrix tool does, and keeps what it learned, so a second size of the same
  model starts at once.
- **A fine-tune is scored.** About a tenth of the data is held out and
  scored before and after training, and the recipe shows it ("Held out: 3.05
  to 0.50"), in red when training made it worse. Training now learns from
  the answers alone, not the prompts.
- **An editor in Build.** Code has tabs, a file tree that folds, line
  numbers, find and replace, go to line, search across the project, Ctrl+P
  to open a file by a few of its letters, new, rename and delete, and a
  terminal under it. Tab indents, Enter keeps the indent, Ctrl+/ comments a
  line, Alt+Up and Down move one. A file an agent changes while it is open
  reloads; one with changes not yet saved says so and keeps them. It works
  while a build runs.
- **Room to think.** A benchmark reply may run to 16384 tokens in a 20480
  token context, so a model that thinks first is scored on its answers and
  not on the budget; a model too large for that context runs with the old
  8192 and 4096, and its result says so. Results count the answers that ran
  out of room, and a run can be made at low, medium or high effort.
- **Paste a picture** into Chat or Build with Ctrl+V, and it attaches the way
  a dropped one does.
- **A provider says how much it holds.** OpenRouter, Groq, Mistral, Together
  and Gemini are asked for each model's context, and the well-known models of
  the rest are known, so a long conversation is trimmed where that model
  needs it rather than at a guess.
- **A chat with no project** offers a few things to start with.
- **Old conversations get names** one at a time between prompts, while the
  delegator is loaded anyway, so naming them never loads a model.
- **Python's download** can be stopped and resumed, after a restart too, and
  a stop never leaves half an install.
- **Closing the window** with files not yet saved in the editor asks first.
- **The delegator decides in a quarter of the time.** The fixed part of its
  prompt is kept read, and every expert's label is scored in one pass: gpt-oss
  routes in 0.4 seconds where it took 1.8.
- **A model that slides its attention fits in less.** gpt-oss, Gemma and the
  like keep most of their cache for a window of recent tokens, and Crucible
  now counts it that way, so a larger context fits on the same card, and a
  conversation carries on from where it stopped instead of reading itself
  again.
- **A model split across cards** is planned from what llama.cpp measures on
  them rather than from the file's header alone, so less of each card is held
  back.
- **Cooks and builds waste less.** A tool call that would read what the model
  is already looking at is not run again. After the goal is met a cook picks
  one change at a time and rests when it finds none, and a command that is not
  installed is not tried twice.
- **Long chats and builds stay quick.** The window is sent only the turns
  that changed, a finished turn is not parsed again on every token, and a
  build's journal goes to the engine a step at a time and to disk every two
  seconds, where it went whole on every step.
- **A new line under the flame**: "An all in one local AI workshop", in the
  README, the installers and `crucible --help`. The README is rewritten for
  what Crucible is now.

Fixed:

- Create's Started and Finished times were blank since 0.9.4: the Models
  tab's "updated 3 days ago" took over the function every page uses for
  times. A test now fails when two of the page's scripts define one name.
- A disabled Start training or Condense button looked like it could be
  pressed.
- After Setup installed a runtime, every loaded model was dropped and
  loaded again once per runtime, and once more after.
- A fine-tune's progress bar never moved: every step arrived stuck to the
  trainer's own progress line and was dropped. A condense's bar did not move
  either.
- A stopped condense left its unfinished file behind, and a condense could
  be offered the size the model already was, or write over a file of the
  same name.
- A CUDA runtime moved to a newer CUDA release kept NVIDIA's older libraries.
  The next one fetches its own, and swaps them in whole instead of copying
  over a set in use.
- Installing a runtime while a model loaded could crash.
- On a Mac, a GGUF model loaded beside an MLX model in use even when both
  did not fit. It now waits, as it does for an expert in use.
- Quitting while an MCP server was starting or answering could hang.
- A chat turn whose orchestrator died stayed on "streaming" for good. It
  ends with the reason now.
- With a provider's expert chosen in the box, the delegator was loaded after
  every reply and to name the conversation, though nothing is routed then.
- A thinking model's speed read twenty thousand tokens a second.
- A WRITE whose line held a sentence instead of a file name asked to be
  approved.
- gpt-oss ran its own apply_patch as a command, which is not here, and its
  task ended with nothing changed. The tools say so now, and point to EDIT.
- A plan written whole but without its last brace was thrown away, and the
  build ran the directive as one task.
- The smallest sizes were measured as if made without their sample, and
  IQ3_XXS was listed as larger than Q2_K.
- The tune panel showed 19.200001px for 19.2px.
- A chat titled by its first words could stop mid-phrase ("Why does water
  boil at").
- The usage line kept the last conversation's share of the context when
  another was opened.
- The installers' dry run and summary showed the default models folder, not
  the one the config names, and did not list Python.
- A release could be published before its runtimes were attached, and an
  install in that window found none. Now the release is published last.

## 0.9.4 (2026-10-23)

Models from Hugging Face in the window, math in replies, the system's font,
the newest llama.cpp, and a long list of fixes from a review of everything
since 0.8.6.

- **The Models tab** searches Hugging Face for GGUF or MLX models, sorted by
  best match, downloads, likes or recently updated. A repository opens to its
  quantizations, each marked as fitting on the GPUs, running partly on the
  CPU, CPU only or too large for this machine, with the one to pick starred,
  and its README. A download shows its progress, lands in
  `models/<author>/<repo>/`, carries on after a dropped line or a restart,
  and is checked against Hugging Face's SHA-256. Ctrl+5.
- **Math is typeset.** `$...$`, `$$...$$`, `\(...\)`, `\[...\]` and LaTeX
  environments in a reply are drawn with KaTeX, which is compiled in;
  chemistry with `\ce{...}`. Copying a formula copies its LaTeX. Experts are
  told replies show Markdown and LaTeX.
- **The system's font**, in place of JetBrains Mono. Settings, General,
  Font picks any installed one, and code uses it too when it is monospaced.
- **Picking an expert in the box loads it**, rather than at the first prompt
  to it. With the delegator on demand, the expert picked stays loaded between
  prompts and the delegator stays away, which left it less of the cards.
- **llama.cpp b11846**, from b11799: it runs flint, RecursiveSI's 40B
  mixture of experts, and the other models of the week. A Crucible that
  updates fetches its runtimes again on its first start.
- **A model this llama.cpp cannot run says so.** Loading flint said "Too
  large for the cards?" to somebody with every layer on the GPU; it was a
  model llama.cpp did not know yet. What llama.cpp said is what is said now.
- **A model that fits on the cards loads.** flint (33 GB) was refused on
  three cards with 36 GB free. The plan moved a 0.7 GB layer onto the card
  that was full, taking it for the 0.25 GB output, and the check set 512 MiB
  aside per card for buffers that take 130 to 180 MB. When the estimate says
  no now, llama.cpp is asked what the load would really take, without
  loading it.
- **An update built from source builds the new llama.cpp.** The build folder
  remembered the tag it was first configured with and went on building that.
- **Code blocks** are drawn the way a chat draws them: the language and a
  Copy button at the top, the code under them, without line numbers.
- **The chat box holds still while typing.** A redraw took away the height
  it had grown to, and the next key put it back.
- **Models moved into a subfolder are found** by the name a seat gave them.
- **A starter model download carries on** after a dropped line or a closed
  window, like the Models tab's.

Fixed, from the review:

- A reply with a fence like ```` ```c++ ```` or ```` ``` python ```` froze the
  window, while it streamed and every time the chat was opened again.
- A page in the preview could run script in Crucible's window.
- On a Mac, downloaded runtimes never installed, and every runtime was
  compiled instead.
- The published CUDA runtime had no kernels for RTX 20 and GTX 16 cards,
  which failed at their first kernel. It is built for Turing to Blackwell now,
  and its name says so; Turing machines fetch it again, others keep theirs.
- An Allow answered after its question had gone approved the next edit.
  With Auto off, a build's finishing pass wrote files without asking.
- Making an app named like a folder in Programs (Windows) could delete it,
  and a quote in its name ran in PowerShell.
- A link in a project to somewhere outside it let a WRITE land there.
- The delegator could be freed halfway through routing a prompt, and a
  larger Batch than a loaded model's aborted Crucible.
- A session or a build journal cut off mid-write was lost; deleting the last
  turn of a chat came back; a failed save said so on every redraw.
- An MCP server entry with an unexpected value stopped Crucible at every start.
- gpt-oss's tool calls for EDIT, FETCH, GIT, PYTHON and START were not
  understood, and an edit became a WRITE of the snippet.
- A WRITE with a ```` ```bash ```` block inside it was cut there.
- The compile fallback built an older llama.cpp and called it current.
- A command that ignores being stopped is killed three seconds later; one
  that prints without end keeps its start and its end; one that leaves a
  server running returns when it is done. Closing the window stops every
  download and command at once, instead of leaving a process behind.
- Train, Remove runtime and deleting a chat no longer freeze the window.
- On Windows, a token given to one command reached every command after it;
  a loaded runtime could not be reinstalled; Restart after a rebuild closed
  the new Crucible with the old one.

Tools:

- **WRITE and EDIT** take `app/[id]/page.tsx` and `routes/$id.tsx`. EDIT
  keeps Windows line ends and a blank last line.
- **READ** numbers a long file's last lines where they are, reads a range
  (`READ: app.py 120-180`), and says when a file is not text.
- **FIND** takes `*.{ts,tsx}`, gives up after 20 seconds, and skips links out
  of the project.
- **CLICK** and **MOVE** take places in the screenshot, which are mapped to
  the screen; on a screen wider than 1568 pixels they missed. A model that
  sees pictures gets screenshots without their words read off, which took
  seconds.
- **GIT** allows `log -C` and `commit -C`, refuses a clone or init outside the
  project, and stops on Stop.

Text: hints cut to a few words, no dashes in messages, and the window is
titled `Crucible: <project>`.

## 0.9.3 (2026-10-21)

The first start after an update runs models again.

- **Runtimes load on the first start after an update.** Updating from 0.9.1,
  Crucible opened the old runtimes at startup, and this llama.cpp turned them
  away. It then downloaded the new ones and could not load those either: a
  module stays in memory once opened, so the new file at the same path got
  the old copy back. No model ran until a restart. A runtime built against
  another llama.cpp now stays closed until its replacement is in.
- **Running the installer again over a current install** no longer warns
  that the runtimes and the fine-tuner are missing. It read "already in
  place" as a failure.

## 0.9.2 (2026-10-21)

Everything Crucible stands on, brought up to the newest, and a window that
opens on Linux with NVIDIA's driver on Wayland.

- **The window opens with NVIDIA's driver on Wayland.** WebKitGTK's DMA-BUF
  renderer ended the program at its first frame, saying only "Error 71
  (Protocol error) dispatching to Wayland display": on KDE Plasma with driver
  615, Crucible 0.9.1 never opened. The renderer is turned off when NVIDIA's
  driver is loaded, for Crucible and for the apps Make it an app makes, and a
  `WEBKIT_DISABLE_DMABUF_RENDERER` set by hand is left as it is.
- **llama.cpp b11799**, from b10678: the models and fixes of more than a
  thousand builds. The runtimes are built from the same tag, so a Crucible
  that updates fetches its runtimes again on its first start.
- **CUDA 13.4.3**, from 13.3.1, for the CUDA runtime Crucible downloads and
  for the NVIDIA libraries it fetches to run it with. It still wants a driver
  from the 580 series or newer.
- **Python 3.14.9**, from 3.12.15. Routing, cooks, PYTHON blocks and
  training run on it. 3.14 rather than 3.15, which is out, because PyTorch has
  no wheels for 3.15 yet. A training environment made on the old Python is
  rebuilt on the first start, and so is the picture reader on Linux, rather
  than left in place starting and importing nothing.
- **PyTorch 2.14 on CUDA 13.2** for fine-tuning, with transformers 5,
  datasets 5 and peft 0.21. A machine whose newest card is older than Turing
  gets the CUDA 12.6 build, which still has kernels for it, and so does one on
  a driver older than 580; the CUDA 12.8 build if that card is a Blackwell.
- **Reading text off pictures** on Linux without tesseract uses RapidOCR 3
  with onnxruntime. The package it used before does not install on Python
  3.13 or newer.
- **A plan with one item where a list goes is read.** A small model that
  wrote `"after": 1` stopped the build with "'int' object is not iterable",
  and `"files": "index.html"` came apart into letters. One item is a list of
  one now, and a task number written as digits counts.
- **A runtime that cannot be compiled says what is missing.** A Vulkan build
  on a machine without the Vulkan headers said "cmake exited with status 1".
  It now says CMake could not find Vulkan, and names the packages to install.
- **CI** installs CUDA straight from NVIDIA: the action it used stops at
  13.3.1, and 13.4 renamed the Windows installers. The actions are at their
  newest versions, and the tests run on Python 3.14.

## 0.9.1 (2026-10-11)

A hotfix for icons.

- **A source install on a Mac has its icon again.** install.sh asked `sips`
  for an .icns straight from the 1024-pixel Mac icon, which it cannot write,
  and hid the failure: the application in /Applications had none. It is made
  the way the disk image's is now -- an iconset of every size, packed by
  `iconutil` -- by one script both use, `packaging/macos/icns.sh`, and the
  installer test makes one rather than only reading the installer's text.
- **The AppImage's window wears the icon.** The window asks the icon theme for
  it, and an AppImage installs no theme; its own share folder is searched
  first now. Its icon is the SVG, as an installed Crucible's is, rather than
  the 1024-pixel PNG filed under 256.
- **Uninstalling takes only its own Mac application.** `crucible --uninstall`
  removed /Applications/Crucible.app whichever install it belonged to -- and
  the uninstaller test, which uninstalls a copy in a sandbox, took the real
  one on every run. It now removes the launcher that execs this binary, or
  the disk image's application the binary is inside, and nothing else; the
  test checks the real one is still there. CI checks the installed
  application has its icon.

## 0.9.0 (2026-10-11)

**Update now.** When a newer Crucible is out, the top bar says **Update** and
Settings → About has an **Update now** button: it downloads the release's
installer for this machine, closes Crucible, installs it and opens it again.
On Windows that is the setup program, run silently over the folder Crucible is
in; on a Mac the disk image's application, swapped in only once it is copied
whole; on Linux the AppImage. A copy built from source keeps the one-line
command.

**The window keeps drawing.** A redraw that failed once -- the state could
not be read -- was never marked done, and the window drew nothing new again:
a model load stopped at 100% as far as anyone could see. Every redraw now
ends, failed or not, and the next one tries again.

**The corner names the models.** The local models at the foot of the right
panel go by their own names rather than their seats', which are on hover.

## 0.8.9 (2026-10-10)

**Build: give it a directive and it makes the software.** A new tab beside
Chat. Type what you want -- "I need a budgeting program that charts my gross
and net revenue" -- and an architect writes a plan of tasks, each task is
given to the expert that fits it, the tasks are worked -- several at once --
with the same tools a chat turn has, the result is checked, and the
architect writes up what was built, how to run it and what is left. The plan is shown before the first task
starts, and *go*, or what to change, is typed into the box; a build can ask
you things on the way, as a cook can, and Stop and finish leaves the project
running.

- **Agents.** The view is the work rather than a log of it. The architect
  and a row per task, with the expert that has it and where it got to, are
  in the side menu under the experts, in sight from every view; click one
  and Build shows its work -- what it was asked, every step it took, the
  files it changed, which open in the code pane. The journal is the same one
  a cook keeps, with the plan and the tasks on top, so History lists builds
  beside cooks and opens them the same way.
- **The experts it needs.** A task is routed the way a HANDOFF is: the
  delegator is shown what it needs and picks the seat. When nobody on the
  roster fits and **Settings, Build** names a model for new agents, the
  build adds a seat for it -- "CSS Layout", "SQL Schema" -- and keeps it,
  with its examples written by the delegator like any seat added by hand.
  That is the cheap half of teaching the experts it needs; for the expensive
  half, every task a provider's model did is recorded, with the files it
  made, in the project's history folder, where Create can take it as data
  to fine-tune a local expert on.
- **Commits as it goes.** After each task that finishes the build commits
  what changed, starting a repository when the project has none, so a bad
  task is a `git revert` rather than an archaeology. Off in Settings, Build.
- **Agents work side by side.** A task starts when the ones it comes after
  are done and nothing running touches its files, up to **Agents at once**.
  A provider's model takes any number of agents together; a model on this
  machine takes one at a time, because two agents on one model only take
  turns at it and throw away each other's cache, and two different local
  models run together when the memory holds both. A build runs on a thread
  of its own, so the chat stays open while it works, and each has its own
  Stop. Underneath: the core and the orchestrator now have any number of
  calls in flight on the pipe between them, each saying whether it is the
  chat's or the build's; a model on this machine is held by a lease while a
  seat uses it, so loading one for the chat can never free the one an agent
  is generating with; and a provider's client takes requests from several
  threads, with Stop cutting only the ones it is for.
- **Frontier models for the heavy lifting, local ones for the rest.** The
  architect marks each task large or small, and with both kinds of seat on
  the roster a large task goes to a provider's model and a small one to a
  model on this machine, each chosen by the delegator from its own kind.
- **Programs for your own computer, made as pages.** Asked for something a
  person uses on their own machine, the architect plans it as HTML, CSS and
  JavaScript, with charts drawn in its own code and nothing from the
  internet, keeping its data through `window.crucible.load()` and `save()`.
  That is the one kind of program every machine runs with nothing
  installed, the one the preview can show as it is built, and the one
  **Make it an app** turns into a program.
- **A change is a sentence.** "Make the button blue", to a project that
  exists, is one task: no plan to agree to, no write-up -- what the agent
  says it did is the account -- and the preview shows the result.
- **What a build learns is kept** for teaching local models: every task a
  provider's model did, with its files; every plan a provider's architect
  wrote, in `teach/architect.jsonl`; and which seat each finished task went
  to, in `teach/delegator.jsonl` -- what a local model would be fine-tuned
  on to plan and to split the work.
- **It knows the machine.** The architect and every agent are told what is
  on this machine's PATH and which shell runs commands, so a plan written on
  a Mac says `python3` rather than discovering, a task later, that there is
  no `python`. And a small model that says DONE to a task it has not started
  is sent back once, when the plan named files and none was written; the
  second DONE is taken at its word and the write-up says what was not made.

**Make it an app.** The preview's page, as a program you open like any
other: everything it uses put inside it, beside a small window program of
Crucible's own -- `crucible-app`, which has no models and no engine in it --
in Applications on a Mac, the Start menu and the desktop on Windows, and the
applications menu on Linux, with no administrator asked. Its data is kept
in your own data folder, so making it again keeps what was typed into it.

**Crucible fetches what it needs.** On the first start, besides its Python
and the runtimes: the programs experts reach for that the machine lacks --
GitHub's command line, Node.js, Chrome's headless shell, MinGit on Windows,
and on Linux a reader for the text in pictures -- into its own folder, put
ahead of the machine's own on Crucible's PATH and nowhere else; and on a
machine with nothing to build with, an open coding model sized to its
memory, seated as Programming. `crucible --install-kit` fetches the same
from a terminal, and Settings, Tools says what is there and fetches what is
missing. The words in a picture are read by what the machine has --
Vision on a Mac, Windows' own OCR engine -- so a local model that reads text
only is given them without tesseract.

**More of what an expert can do.**

- **EDIT** changes part of a file with SEARCH and REPLACE blocks, matched
  line by line when the indentation was copied wrong and refused when the
  lines are in the file twice -- where a small model rewriting a whole file
  to change one color was the likeliest way to break it.
- **FIND** searches the project's files for text or a pattern, `in *.css`
  for some of them, without what the project depends on.
- **RENDER** draws an HTML page or an SVG into a PDF or a PNG with the
  headless browser: how a model makes a document or a picture.
- **TOOL** calls a tool of an MCP server added in Settings, Tools -- GitHub's,
  a database's, any of them -- for every expert, local or not. Its tokens stay
  in the config and are never sent to the page.
- An action after a NOTE in the same reply is the call: a 14B coder that
  wrote "NOTE: starting the task" above every WRITE had every WRITE thrown
  away, eight rounds running. A reply that is only a note is idle now, and
  the agent is told to act.

**Code, Source, Preview.** Three panes beside the agents, for a project
whether or not a build is running.

- **Code** is the project's files: a tree, and a file opened to read -- or
  to edit and save, with Ctrl+S -- or a picture looked at.
- **Source** is version control: the branch and remote, what changed since
  the last commit with the diff of any file, a commit box, Pull and Push, a
  box for any git command, and the history. With `gh` installed, **Publish
  to GitHub** makes a repository for the project and pushes it, and
  **Ship** runs the command that packages it -- the plan's, or yours -- and
  tags a release. With the project on GitHub, the latest **CI** runs are
  listed, passed or not.
- **Preview** shows an HTML page of the project in a frame, with its
  stylesheets, scripts and pictures put inside it by Crucible, or a page by
  address -- the server a build left running. **Pick an element**, and a
  dashboard beside the frame shows what it is and the things most worth
  changing by eye: padding, margin, gap, font size, font, weight, color,
  background, rounding, alignment, width -- each applied to the page as you
  change it, with a plus and a minus to nudge the lengths. **Apply to
  source** makes the whole set in the stylesheet as a build of one task,
  because a change the page forgets on reload is not a change -- and the
  page reloads with it. One pick ends the picking, as a browser's inspector
  does. The page is given `window.crucible.load()` and `save()` before its
  own scripts run, so an app keeps what is typed into it while it is
  previewed. A build that finishes with a page shows it, and an open
  preview shows a page again as an agent rewrites it -- or, in the middle of
  tuning, says it has changed rather than throwing the tuning away.

**The tools: what an expert can do, local or not.** Both the frontier
models and the local ones now get the same set, in the same text protocol
every model can follow, each group behind its own switch.

- In a trusted folder, as before: LIST, READ, WRITE, RUN -- and RUN can
  name its shell, `RUN zsh:`, `RUN powershell:`, `RUN cmd:`, `RUN fish:`.
  READ now reads a PDF, a Word file or a spreadsheet as its text, a web
  page as its source -- tags and all, since an expert reading one is about
  to change it -- and a picture as a picture, to a model that sees one.
- **PYTHON:** followed by a block runs it on Crucible's own Python, in the
  project. **GIT:** runs git in the project, and **GH:** GitHub's command
  line when it is installed: `GIT: log --oneline -5`, `GH: pr list`. An
  argument that would take git somewhere else -- `-C`, `--git-dir` -- is
  refused; the rest is git.
- **START:** runs a command and leaves it running -- a development server
  -- named p1, p2; **LOGS:** reads what it has printed and **STOP:** stops
  it. They outlive the turn and the cook, and are stopped when Crucible
  closes; **Settings, Tools** lists what is running.
- With the web on: **SEARCH:** as before, and **FETCH:** reads a page as its
  text, rendered in a headless Chrome, Chromium or Edge when the machine has
  one -- scripts and all, which a documentation site needs -- and through
  curl when it does not. Search's default provider is **DuckDuckGo** now,
  which needs no key and no server; Wikipedia, searxng and Brave are still
  there. A config that says wikipedia keeps saying it.
- **Using the computer.** Off until it is switched on in Settings, Tools,
  and the one switch there worth reading twice. On, an expert can
  **SCREENSHOT:**, **CLICK:** a pixel, **MOVE:**, **TYPE:**, press a
  **KEY:** -- enter, ctrl+c, cmd+shift+s -- and **SCROLL:**, with what each
  platform already has: `screencapture` and `osascript` on a Mac, `xdotool`
  and a screenshot tool on Linux, PowerShell on Windows. A screenshot goes
  to a model that sees pictures as a picture; with **tesseract** installed,
  a local model that reads text only gets the words off it. The pictures a
  tool makes are in the transcript and the journal as something to open,
  by path, so a journal does not carry a megabyte a step. On a Mac the
  first screenshot and the first click ask for Screen Recording and
  Accessibility; the tool says so when they are refused.

Nothing of any of this is linked into Crucible or distributed with it: git,
gh, the browser, tesseract and the screen tools are programs the machine
has or does not, run the way curl is, and THIRD_PARTY.md names them.

**Cook is folded into Build.** A cook was one goal worked in passes until
it was stopped, and a build is the same work with a plan on top: the same
tools, the same journal, the same asking and handing over. One tab does both
now. A directive about a project that already exists -- "make the failing
tests pass" -- is planned and worked like any other, and a cook from before
opens from History as it always did. `cook.start` stays on the surface for a
caller that wants the plan-less loop.

**Agents in the side menu.** Under the experts, a build's agents: the
architect, and one for each task, saying whose it is and how far it has got,
each opening its work in Build. With the side menu open the Build view gives
the work the whole width; folded, it lists them itself, and the rail keeps a
dot for each agent at work. A seat a build made for itself is on the roster
with the rest -- routed to, edited and ejected like any seat, and marked in
the config file with `"origin": "build"`. A seat at work in a build is lit,
and clicking it opens the task it has; clicking an idle one opens its
settings as before.

**The models at work, in the corner.** The foot of the right-hand panel
shows the local models in memory -- the delegator and each expert, with its
share of the machine's memory -- and under them the frontier model in use:
what it has been asked this session and this month, what that cost at list
prices, how much of each rate limit its provider says is left, and how full
its context is. Every request to a provider is counted, the chat's and each
agent's alike, with cached tokens counted apart because they are billed for
less. Providers do not publish prices where a program can ask, so the list
comes from LiteLLM's, fetched at most once a day and only once a provider
is added; a model not on it shows its tokens and no cost rather than a guess.

**The Scratchpad is out of sight.** A chat with no project keeps its folder
in `~/.crucible/Scratchpad` now, hidden -- by its name on a Mac and Linux,
by the folder's attribute on Windows -- rather than in a `~/Crucible` in every
listing of the home folder. The first start moves the old one, and every
chat, build journal, recent project and trusted folder that named a path in
it follows; a folder an older Crucible made again while it was still
running is merged back rather than duplicated.

**Code is colored everywhere it is shown, HTML included.** HTML, XML, SVG
and Vue are colored by tag, attribute and value, with what a `<style>` and a
`<script>` hold colored as CSS and JavaScript; CSS by selector, property and
value; Markdown by heading, list, code and link, a fenced block in its own
language; and some thirty more, from PowerShell, batch files, Dockerfiles and
Makefiles to C#, Swift, Kotlin, Elixir, Haskell, Terraform and TeX. A
Dockerfile or a Makefile is known by its name. And the code pane's editor
colors what is typed as it is typed: the text is edited in a textarea with
clear letters over the same text colored, so undo and selection are still
the textarea's own.

**A local model that sees.** A GGUF with its `mmproj` projector beside it --
the way vision models are published -- is given pictures as pictures, read
by llama.cpp's multimodal library, instead of the words in them.

**An edit a small model gets nearly right is taken.** EDIT now takes off
READ's line numbers when a model copies them with the lines, and matches with
blank lines set aside; when nothing matches, the nearest lines in the file are
said back, numbered, so the next try copies the file's own text rather than
the model's memory of it. A 14B coder that had spent eleven rounds on "those
lines are not in the file" was the reason. A refused edit keeps the blocks
the model wrote, so the step shows what it tried beside why it did not apply
-- one turned out to be Chart.js's documentation example, recited -- and when
nothing like them is in a short file, the model is told to write it whole. A
block that goes straight from SEARCH to REPLACE takes its lines out when
nothing follows the marker, which is how a small model asks for a deletion;
when the lines after it share one with the SEARCH, the marker was the divider
and they are the new lines -- read as a deletion, a style change once dropped
the very rules it was changing -- and anything else is refused with the shape
to use. READ's line numbers copied into the lines a model writes come off
them, rather than landing in the file as text.

**A build does what it is told about its size, and checks only what can be
run.** Asked for "in one task", it is one task, whatever the architect cut it
into: the pieces become that task's steps. A "check" the architect wrote as a
description -- "open index.html in a web browser and verify the charts" -- is
not run as a command, where it failed and cost a task spent making a sentence
pass; a page app has no check, since the page is shown rather than run.

**Crucible's icon, everywhere.** On Windows the icon is inside `crucible.exe`,
so the taskbar, Explorer and the window itself show it rather than Windows'
blank one. On Linux the window says it is `crucible`, which is how the
desktop matches it to its menu entry, and names its themed icon for the
window managers that draw a window's own. `packaging/macos/dmg.sh` stops at
the bundle when asked for a `.app`, so a bundle made to look at is the one a
release ships, icon and signature included.

**Fewer dots.** The parts of a line are set apart by space now rather than by
a dot between them.

**A Mac is not asked to compile Vulkan.** The first start fetched Metal and
then reported Vulkan as a failure beside it, on every start, because Vulkan
on a Mac is MoltenVK with a Homebrew toolchain and no prebuilt module. Metal
is the GPU on a Mac; Vulkan stays on the Runtimes page for anyone who wants
it, and the red card is gone.

**Smaller things.**
- Ctrl+2 is Build; Create and History are Ctrl+3 and 4.
- Running the test suite opened a Crucible window each time: the test that
  asks every method of a surface with nothing behind it asked `self.restart`,
  which started the built program. A restart now needs a window to close.
  The same test asked `trainer.remove`, which took away the real training
  environment on every run; it asks in a data folder of its own now.
- A model on MLX's server is given `top_k`, `min_p` and the repetition
  penalty, as a GGUF is; without the penalty gpt-oss-20b wrote the same
  SEARCH block until it was stopped.
- One call runs per reply, and a second one is named in the result, so the
  model sends it again; an EDIT ends at the next call, where a second EDIT's
  blocks, for another file, used to be tried on the first.
- An MCP server starts on a machine with no data folder yet: the folder for
  its log is made first.
- On a Mac, `tests/test_install.sh` stopped after its first few checks and
  reported success: bash 3.2 treats an empty array as unset. It runs all of
  them now, and six that had gone stale were brought up to date.
- A failed C++ test on GitHub Actions is an annotation on the commit, naming
  the case, the file and the line, which anyone can read without signing in.
- A build left mid-way -- Crucible closed while it ran -- says interrupted in
  History, rather than asking or working for ever after.
- The preview closes a script whose closing tag is written in capitals.
- `RUN: RENDER: index.html to page.png` -- one of the verbs handed to the
  shell, where it was a command not found -- is taken as the verb.
- The settings have a **Build** page: who plans, the model for new agents,
  whether to show the plan first, commits, and rounds per task.
- The orchestrator protocol is 2: a journal step says which task of a build
  it belongs to and where any picture it made is, and a journal from before
  reads as a cook with neither.

## 0.8.6 (2026-10-06)

A hotfix for three things found in 0.8.5.

**Scrolling up while a reply streams.** The chat followed the bottom for anyone
within 80 pixels of it, measured at every redraw -- and a reply redraws up to
thirty times a second, as does the delegator's loading ring after one. A mouse
wheel on Windows, or a trackpad on a Mac, moves a few pixels at a time, so the
reader was always "near the bottom" and was pulled back before getting
anywhere. Whether to follow is now decided by what the reader does: turning the
wheel up, or scrolling up any other way, lets go at once; coming back to the
bottom picks it up again. The test window in Create had the same fault, worse:
it held its transcript at the bottom on every redraw.

**Delete chats, and take projects off the list.** A bin shows on a recent
chat or project when the pointer is over it, and asks first. A chat is deleted
for good, and a chat with a scratch folder of its own takes the folder with it.
A project is only taken off the list: its folder is not touched, and opening it
again puts it back.

**Less text.** Settings, Create and the dialogs said a paragraph where a few
words do, and now say the few words or nothing. Messages that point at a
setting call it by the name it has on screen -- "Longest reply", not "Max
tokens", which no screen said. On **General** the models folder comes first. **Generation** no longer has *Show a reasoning model's
working*: each reply's thinking starts shut, and opening one keeps that one
open. A reply's thinking is saved with the conversation now, so a chat opened
again has it to open; it is still never sent back to the model.

## 0.8.5 (2026-10-05)

**Crucible fetches everything it needs.** A download carries the program and
nothing else, and for a long time the rest was a visit to the settings screen.
Now, on its first start, Crucible fetches what is missing in the order it is
needed, with the progress above the empty chat: its own Python, the compute
runtimes this machine can use (the CPU always, CUDA with NVIDIA's libraries
where there is an NVIDIA driver, Metal or Vulkan), and the training
environment. A chat works as soon as Python and a runtime are in; anything that
fails says why and has **Try again**. `crucible --install-python` does the
first part from a terminal, and the installers run it. Models are not among
what it fetches: those are always yours to bring.

**Its own Python.** A pinned CPython 3.12 build from the python-build-standalone
project, checked against the SHA-256 compiled into Crucible and unpacked into
its data folder. The training environment is built from it, so fine-tuning no
longer needs a Python on the machine -- a Mac or Windows PC usually has none --
and the installers no longer ask a Linux system for one.

**Routing and cooks run in Python.** The two pieces of orchestration --
deciding which expert answers, and the cook loop -- are a Python package now,
`scripts/orchestrator`, run in a process of its own on Crucible's Python and
spoken to over a pipe. The core keeps what must not be duplicated: the models,
the cards, the trusted folder and its tools, the journal. The router was moved
without changing a decision: on the 54-prompt benchmark it picks the same
expert as before for every prompt, with the same confidence, and
`crucible-routebench` now measures the Python router the app actually runs.

**Routing that is not fooled by the order of the list.** A delegator leans
towards a seat for where it sits on the roster as well as for what it is --
gpt-oss-20b, shown five experts, sent biology questions to Chemistry because
it was fourth. The roster is now shown three ways -- as listed, reversed, and
turned halfway -- and the three answers averaged, and the delegator is asked
for the subject's name, which is what it is scored on. On a five-expert roster
of fifty questions: LFM2.5-1.2B from 45 to 49 right, gpt-oss-20b from 39 to
48; on the nine-subject benchmark, gpt-oss-20b from 50 to 54 of 54 and LFM
unchanged at 50. With gpt-oss as the delegator a pH question goes to Chemistry
now; LFM still finds it as much Mathematics as Chemistry, and below the
confidence floor, so with a default expert set it goes there. The price is a
routing pass three times over: a few hundred milliseconds with a small
delegator, a second or two with gpt-oss.

**Naming a chat and writing an expert's examples are Python's too**, like the
routing they serve. A reasoning delegator's thinking no longer ends up as a
chat's name -- with gpt-oss as the delegator, chats were named after their
first words because its answer came after its working.

**Nothing is loaded until it is needed.** The delegator used to load the moment
Crucible opened. It now loads for the first prompt, and is brought back after
each one for the next; opening the window costs a card nothing. Changing the
delegator, or a runtime arriving, no longer loads one either.

**Hardware settings take effect.** A loaded model keeps the cards it was loaded
onto, so a change in Settings → Hardware -- the mode, the order, one card,
VRAM only -- or to a seat's context or GPU layers did nothing until Eject or a
restart. Whatever a change affects is now let go, and the next prompt loads it
the new way.

**MLX folders, however they are kept.** A folder of MLX models is found four
levels down -- in a folder of them, a publisher's folder inside that, or
Hugging Face's own cache -- and a models folder that is itself one MLX model is
listed too. On a Mac the training environment Crucible now fetches on its first
start is also what runs them, so they are offered rather than marked "cannot
run here".

**Windows: no more closing when a prompt is answered.** A command's output on
Windows is in the console's code page, not UTF-8 -- and so is a Latin-1 file
anywhere -- and saving a conversation that held some threw from the window's
own thread, which ended the program. Command output is now read in the
console's code page, everything kept is written as UTF-8 whatever it held, and
nothing the window does after an answer can end it. And should Crucible ever
crash again, it writes where to `crash.log` in its data folder and says so the
next time it starts.

**Windows: System32 is not a project.** Older versions opened whatever folder
they were started in -- System32 from the Start menu, the install folder from a
shortcut -- and remembered it. A drive's root, the home folder itself, the
system's folders and Crucible's own are never listed as projects or recent
chats again, and never remembered.

**A delegator too big for its card finds another.** The delegator was given one
card of its own -- the last in the priority order -- on the assumption that it
is small. A 20B delegator did not fit on a 12 GB card while a 16 GB one beside
it had room, and routing fell back to keywords with a long warning in the chat.
It now goes to whichever card holds it, and is divided across them when none
does.

**The chat is the conversation and nothing else.** What Crucible has to say --
a setting applied, a runtime ready, a model that would not load -- goes to the
status line at the top of the side menu, whose hover lists the last few. A
delegator that could not be loaded is marked on its own row, with the reason.

**Smaller things.**
- A code block a model left unlabeled is colored in the language its code is
  written in, and a script's first line written above the fence -- gpt-oss
  writes `#!/usr/bin/env python3` there -- is put back inside it.
- A cook that keeps going in circles is stopped, as it was always meant to be:
  restarting it reset the count that would have, so it never was.
- A cook's thought is cut at a word in the journal, not through one.
- "no expert has no model" now reads "no expert was named".
- `crucible-routebench --cases FILE` measures a roster of your own, and
  `crucible-smoke` sends one prompt through the whole engine with no window --
  which is how a Windows build is run here under Wine.

## 0.8.1 (2026-10-05)

**The macOS download opens.** The disk image's application was not signed at
all, so on Apple Silicon a downloaded copy was "damaged" to Gatekeeper -- and
damaged has no Open Anyway. It is signed ad hoc now, every library and then the
bundle, and checked the way Gatekeeper checks it before the image is made. It
is still not signed with an Apple certificate, so the first open asks: System
Settings → Privacy & Security → Open Anyway, as the image's read-me says. The
application has an icon of its own on the Mac, drawn to Apple's grid so it sits
at the same size as its neighbors in the dock.

**MLX models.** A folder holding an MLX model -- a `config.json` and its
weights as `.safetensors`, the way LM Studio and the mlx-community uploads lay
them out -- is listed in every model menu and runs on Apple Silicon through
MLX's own server, started from the training environment's Python on this
machine. The models folder is read two levels deep for GGUF files as well, so
LM Studio's `publisher/model/` folders need no moving.

**Choose who answers, and how hard it thinks, from the box.** Two menus beside
the **+**: *Delegator* -- which picks an expert for each prompt -- or one
expert, to send every prompt to it until changed back; and reasoning effort,
moved here from Settings → Generation. A model with no effort setting is not
sent one: a local model gets the line only when its template reads it.

**A recent-chats panel, and chat with no project open.** A panel on the right,
folded and widened like the side menu, lists recent conversations across every
project, each named for what it is about -- the delegator reads the first
exchange and writes two to four words, "Math homework" -- and below them the
projects you have opened. Choosing a conversation opens its folder and carries
on with the expert's memory of it; choosing a project opens it. **New chat**
starts a conversation that belongs to no project: its first message makes it a
scratch folder of its own, `~/Crucible/Scratchpad/<when>`, for anything it
makes. Opening and switching projects happens here now, and the project button
is gone from the top bar, which keeps only the path of the folder the chat works
in. Clicking the path opens that folder in the system's file browser -- Files,
Nemo or Dolphin, Finder, Explorer.

**The window remembers its shape.** The side menus' widths, the box's height and
the expert prompts go to were kept in the webview's own storage, which did not
outlive the window. They are kept in a file of Crucible's own now, and come
back when it starts.

**An empty code block before an answer is gone.** A model given tools to look
at a project looks -- and a new chat's folder has nothing in it, so the listing
came back blank and was drawn as an empty box. A command that prints nothing
is not drawn; an expert is told when the folder is empty; and a chat turn does
not run the same command twice.

**Smaller things.**
- Send is an arrow in an orange box; Stop, while something runs, the same box
  in gray. Auto says whether it is on, *Auto on* or *Auto off*, at one width.
- A reopened conversation shows what it cost, rather than carrying over the
  count of whatever was open before it.
- The chat no longer opens with a line per device and the GPU split, which
  Settings, Hardware already shows; opening a project or a chat's scratch
  folder is not announced in it either, since the top bar shows the path;
  nothing is written under *Ask anything* and its suggestions; and Send, Auto
  and the effort menu have no hover text.
- Settings → Runtimes could call every runtime idle, driving nothing, though a
  model was running on one: it showed what the window was told at startup,
  before the engine had loaded any. It asks again each time Settings opens.
- The right-hand panel's titles and buttons stay on one line however narrow it
  is dragged; a title is cut short before a button wraps.
- Cook's empty screen and the README say what a cook does: works in passes,
  each improving on the last, until you stop it. They said "until it is done",
  and the README still asked for a time limit the screen stopped taking in
  0.7.1.

## 0.8.0 (2026-10-05)

**Attach files, photos and folders.** A gray **+** at the bottom left of the
box -- in Chat and in Cook -- opens a menu: *Add files or photos* (Ctrl+U) and
*Add folder*, each through the platform's own file dialog. What you choose sits
in the box as tiles above the text: a picture as itself, a PDF as its first
page, anything else as its name and type, each with an × to take it out. Keep
typing and send them together. PDFs, `.docx` and old `.doc`, `.xlsx` and
`.xls`, `.pptx` and `.ppt`, OpenDocument, RTF, EPUB, HTML and every kind of
plain text are read into the prompt, above what you typed and cut to what fits
the expert that answers, with the cut said out loud. A folder sends its
readable files and skips `node_modules`, build output and `.git`. Pictures go
to a provider's model as pictures, shrunk to 1568 pixels; a model on this
machine is told one was attached that it cannot see, and a provider that
refuses pictures gets the text and a line saying the picture was left out.
Everything is read here -- miniz for the zip-based formats, Crucible's own
readers for the rest, and `pdftotext` or `catdoc` when the machine has them.
A conversation and a cook's journal keep what was attached, and Ask again
sends it again.

**Or drag them onto the window.** Anything dragged over Crucible blurs the
window behind an outline in the flame that says *Drop files or folders here*,
and what you let go of goes in the box -- Chat's or Cook's, whichever is
showing, and Chat's from any other view. When the box is shut the outline
turns gray and says why. On Linux the files are attached where they are; on
Windows and macOS, whose webviews never tell a page where a dropped file
lives, Crucible keeps a copy in its own folder for two weeks and attaches
that.

**A downloaded CUDA runtime starts.** The prebuilt CUDA backend needs NVIDIA's
CUDA runtime and cuBLAS libraries, which the driver does not include, so on a
machine without the toolkit it installed and then could not load. Installing
it now fetches those two from NVIDIA's own download site and puts them beside
it; Settings says when a CUDA runtime is installed but missing them, and
Reinstall fetches them. Installing no longer asks for `nvcc` before it has
tried the download that does not need it.

**Loading stuck at 21% is fixed.** With **Dedicated VRAM only** on, models
were read with direct I/O, and on the Vulkan backend llama.cpp's upload from a
direct read waits on an event that never fires: the load stopped at whatever
percentage it had reached and nothing, Stop included, could end it. On Vulkan
the model is now memory-mapped instead; the setting still refuses a model that
will not fit, which is the part of it that matters.

**A cook acts with gpt-oss.** That model calls tools in a format of its own --
a message addressed to `container.exec` or `functions.write` -- and sometimes
writes `LIST: .` where a channel name goes. Every one of those used to read as
an empty reply, and a cook would answer "(said nothing)" hundreds of times.
They are translated into the commands they mean now, a round with nothing in
it no longer goes into the model's own history, and a cook that takes no
action eight rounds running stops and says why.

**Stopping does not lock anything up.** Stop now on a cook that was asking you
a question left the engine waiting for an answer that would never come, and
every later request queued behind it. It wakes now, as it already did for an
edit waiting on you. Stop also interrupts a prompt partway through being read,
and a handoff that could not load its new expert no longer carries on with the
old one's freed memory.

**The delegator is back before you need it.** It is loaded when Crucible
starts and again the moment a prompt or a cook ends, however it ended, while
the box is already free for the next prompt. "Load on demand" decides only
when it is freed -- the instant it has routed -- not when it returns.

**Priority order fits what even mode fits.** The check before a load measured
each card's share as an average layer, and priority mode fills the first cards
with real layer sizes right to the top -- so it refused models that loaded in
even mode on the same cards. It counts the actual layers now.

**One models folder.** Every model dropdown -- the delegator's, each expert's,
New expert's -- lists the models folder and the providers' models, and a
fine-tune made in Create is written into that folder when it finishes. The
per-seat Browse buttons are gone; **Change folder** is beside the list.

**Smaller things.**
- The loading ring is a circle again, with the percentage in its middle. It
  was rotated about the wrong point and swung half off itself, over the name.
- Adding a provider asks for an address, a key and a model, with a template
  list to fill the address in. Which API it speaks is worked out from the
  address.
- **Auto** is on the Cook screen too, and a cook asks before it writes when it
  is off. The duplicate checkbox in Settings → Tools is gone.
- Settings → Hardware no longer asks which card holds the output in priority
  mode.
- Create is titled Create, with New expert under its one line of explanation.
- The macOS build compiles again.
- An edit you allow stays in the transcript the way it was offered: a new
  file as colored, numbered code, a change as the lines that moved, matched
  up so a line it left alone reads as left alone. It used to turn into a gray
  unified diff the moment it was written, and its count agreed with neither.
- What an expert says before reading or writing a file and what it says after
  are two paragraphs, and an answer that took several actions keeps what it
  said before each one. They used to run together mid-sentence, or replace
  each other.
- The line beside the expert's name no longer says "router model" on every
  turn; it names how a turn was routed only when it was unusual -- pinned, a
  fallback, keywords.
- On Windows, a path with an accented letter in it -- a project, the models
  folder, an attachment -- is found. Windows read Crucible's UTF-8 paths in
  its old ANSI code page; the program now declares UTF-8 as its own.

## 0.7.5 (2026-10-04)

**An expert can be a model that is somewhere else.** A seat is a name, a
description and a model, and the model no longer has to be a file: it can be
Claude through Anthropic's API, or anything that speaks the OpenAI one --
OpenAI, Gemini, DeepSeek, Moonshot's Kimi, Cloudflare Workers AI, OpenRouter,
Groq, or a llama.cpp, Ollama or LM Studio server on your own network.

- **Settings → Providers** adds one: an address, a key, and the models it
  offers, which it can be asked for. A key typed there is written to the config
  file, and the screen says so; `env:NAME` reads it from the environment
  instead.
- A provider's model is picked for a seat like any other, and can be the
  **default expert** -- the one that catches what the local ones could not
  place.
- **Nothing is sent until you set that up**, and a seat that leaves the machine
  is marked as one. The delegator stays local: it is asked for a probability
  per expert, which no provider's API gives.
- Reasoning arrives in the same "thinking" disclosure, token counts are the
  provider's own, and Stop interrupts a request rather than waiting for it.
- When Claude declines a request the turn says so, and what had streamed is
  not left on screen as an answer. Against Anthropic's own API, a declined
  request may be answered by another of its models; the transcript says when.
- `/physics why is the sky blue` sends a prompt straight to that expert.

**An expert no longer has to be trained.** **New expert** -- on Settings →
Experts -- takes a name, a description and a model you already have. Create is
still how you fine-tune one; this is how you use one as it is. **Eject** takes
a seat off the roster.

**The window stops freezing.** Everything the page asks for used to be
answered on the thread that draws, so opening Settings waited for a disk scan,
a hardware probe and a Python interpreter. The slow questions are answered on
threads of their own now, the state is pushed to the page thirty times a
second rather than once per token, and a finished turn is drawn once rather
than on every push.

**Browse opens the system's own file dialog** -- its bookmarks, its mounted
drives, the last place you were -- for a project, the models directory, a model
for a seat, and every "or from this machine" in Create. Crucible's own picker
is still there for a desktop with no dialog to give.

**Where things are, at a glance.**
- The project's path is in the top bar, beside the button that changes it,
  and the window's title is the project's name.
- A model that is loading shows a ring that fills, with the percentage in it,
  on the line of its name -- the delegator's as well as an expert's.
- The status line is at the top of the side menu, and a line runs from the
  delegator to whichever seat has the turn.

**The rest of what the old window did.**
- **Settings has no Save buttons.** Every control applies as it is changed.
- **Create is a six-step dialog** -- Name, Base model, Data, Tools, Target,
  Review -- with what a choice would cost beside the choice: the memory a
  method needs against what the machine has, the size of what comes out. A
  run shows its loss as a curve. A run that finishes is written back to its
  recipe whichever view you are on.
- **Chat** says what is missing before a first answer -- no project, no
  runtime, no model -- with the button that fixes it, and offers somewhere to
  start when nothing is. The box is several lines and grows. What an expert
  did is shown where it did it rather than folded away. Scrolling up stays
  where you put it, with **Jump to latest** to come back.
- **Cook** shows the goal, the state, who has had the work, and what changed
  on disk -- and says so in red when a cook that claims to have finished
  changed nothing.
- **Hardware** names its modes and says why a setting cannot work on this
  machine rather than letting it be set. **Runtimes** lists what each is made
  of. **Training** can be removed. **About** says what version this is, where
  everything is kept, and exactly what leaves the machine.
- Notices -- "opened demo", "Physics has joined the experts" -- reach the
  transcript; the list they were written to was read by nothing.
- Ctrl+1 to 4 switch views and Ctrl+, opens Settings. The gear is a toggle.

**Underneath.** The page is a stylesheet and a script per view rather than
one file, assembled at build time by CMake alone. Each view is a function from
the state to markup, which is what lets the tests draw every screen and dialog
with no browser. The surface behind it is a table of methods split by subject,
and one curl wrapper replaced four -- which also took a search key off a
command line where any process on the machine could read it.

## 0.7.1 (2026-10-04)

**The interface reaches parity with the window it replaced.** The webview
shipped in 0.7.0 with four things missing and two glitches; this is them.

- **The side menu folds and resizes.** A button in the top bar, and the edge
  is a handle. Closed is a width rather than a mode, so the button and the
  drag do the same thing, and below a threshold it becomes a rail of dots
  rather than nothing. **Eject** and **Manage experts** are back on it.
- **A turn can be stopped, asked again, or deleted**, from controls that
  appear when you hover it. While something is running the only offer is
  Stop, and only on the turn that is running.
- **The token tally is always on screen** and belongs to the composer rather
  than sitting below it. It used to appear only after the first reply, and
  the gap it appeared in showed the page's background through it.
- **A cook runs until it is done or until you stop it.** The minutes box is
  gone -- it asked you to commit to a number before you knew what the work
  was. **Stop and finish** makes the wrap-up pass that leaves the project
  working; **Stop now** does not.
- **The Create wizard asks in the order you answer in:** search Huggingface,
  then "or from this machine", for the base model and the data both. The data
  box has its own search now.
- **Settings** is a gear again, and has the controls it was missing: Browse
  for the models directory, keep-the-delegator-loaded, a confidence floor;
  New expert, Rescan models and a default expert; sliders beside the number
  boxes for temperature, top P, top K, min P and repeat penalty, and the
  context-truncation choice; the order the GPUs are filled in; runtimes that
  open to show what they were built from, and can be deleted; a command
  timeout slider, and a web-search section that reveals its settings when it
  is switched on.

**The chat reads like a transcript again.** What you asked sits in a card
with the flame down its edge rather than as a line of body text under the
word "you". Above each answer is who gave it and how the delegator got there
-- `Mathematics · 67% · router model · swapped in 100.4s` -- and under it what
it cost. A fenced block has a header saying the language and how many lines,
a copy button, and a numbered gutter beside the code. Inline code is a name
rather than more prose. Turns are separated by a rule.

**A file an expert wants to write is shown as the file.** The same block the
reply's code is drawn in, tinted green for a new file, with **Allow** and
**Deny** under it. A change to an existing file shows the lines that move
rather than the whole thing, because the rest of the file is not what is
being decided.

**Fixed:** opening **Create** or **Settings** froze the window. Both awaited
everything the view needed before drawing it, on the thread that draws, and
three of those calls touch the machine. The view is drawn first now and each
answer arrives into it. **Browse** on the models directory appeared to do
nothing: it wrote the chosen path to the input, and the redraw that followed
rebuilt the page from the configuration and wiped it. Deleting a turn changed
the transcript without waking the page, so it stayed on screen. "Keep the delegator in memory" on the Hardware page was
reading a setting that does not exist at that path and never did anything; it
is on General now, where the setting actually lives.

## 0.7.0 (2026-10-04)

**The window is the platform's own webview.** Dear ImGui, GLFW and OpenGL are
gone. Crucible draws itself in WebView2 on Windows, WKWebView on macOS and
WebKitGTK on Linux, on a page compiled into the binary -- no server, no port,
no browser tab, and nothing fetched at runtime. There is no `--ui` flag,
because there is nothing left to choose between. On Linux this adds one
dependency, `libwebkit2gtk-4.1`, which the installer checks for and names.

Everything the window did, the page does: chat, cook, create, history, and all
eight settings pages. Replies stretch the full width of the transcript with a
margin rather than sitting in a narrow column, and code blocks are colored.

**Four things that quietly stopped happening.** The old interface did them
once a frame and a page has no frames: conversations were not written to
history, the delegator's routing examples were not folded back into the
config, the daily update check never ran, and a compute runtime could not be
built from the settings screen. All four are back, on the one thread that
corresponds to a frame.

**Trying a fine-tune before keeping it.** A trained model opens a window that
really runs it, on a seat that exists only while the window is open and is
never written to the config. **Finish** keeps it and gives it a seat the
delegator can route to; **Edit** goes back to the fine-tune parameters.

**A folder path can be typed or pasted.** The picker's path line is an input
now. Clicking down from the home folder is fine for a folder you are looking
for and tedious for one you already know.

**Fixed:** text interpolated into an HTML attribute escaped only `<` and `>`,
so a quote in a model name or a Huggingface search result could break out of
the attribute it was in. CMake keywords were never highlighted, because the
case-folding uppercased a word and compared it against a lowercase list.
Counts read "1 turns".

**Internal:** `util/markdown`, `util/syntax`, `util/code_lines` and
`util/display_scale` are deleted -- about 2,300 lines that existed to serve
the ImGui renderer. The first three are JavaScript in `ui/render.js`, which is
a separate file from the page so that a test can run it without a document;
`tests/test_ui_js.cpp` evaluates it in JavaScriptCore, the engine WebKitGTK
gives the webview, so their cases carried across rather than being dropped.

**Known issues.** The interface is new and this release does not pretend
otherwise:

- The sidebar does not collapse yet.
- A prompt or a reply cannot be canceled, asked again or deleted from the
  transcript. The engine can do all three; the page has no buttons for them.
- Opening **Create** or **Settings** stalls for about a second the first time.
  Each fetches what it needs on the way in, on the thread that draws.
- The composer can shift upward, and because it is drawn in the background
  color the move reads as the window jumping rather than as a control moving.

## 0.6.5 (2026-09-28)


**Create is a list of experts, not a form.** The tab used to open on step one
of eight whether or not you had come to fill anything in, with the models you
had already made listed in a rail beside it. It opens on them now: what has
been made, what each one is for, what it was built from, and where it got to.
Making another is a **New expert** button that walks the same questions through
a wizard and gets out of the way when the run starts.

**A recipe has a life now, and the list is sorted by it.** Draft, training,
ready to test, finished. Starting a run closes the wizard and puts the model in
the list as training; clicking it opens its own page, with its specs and its
progress. Finishing is what puts a model on the roster -- so a half-trained
adapter no longer becomes routable because a file with its name turned up on
disk, which is what the old "has it got a path" test amounted to. Recipes
written by 0.6.0 and earlier are read as ready to test when they point at a
file and as drafts when they do not.

**A test window, and it really runs the model.** Ready-to-test opens a window
that seats the candidate and talks to it through the same engine Chat uses --
one model host in the process, so the seat is temporary and never reaches the
config file. **Finish** keeps it and gives it a seat on the roster, with its
description as what the delegator routes on; **Edit** goes back to the
fine-tune parameters.

**Crucible trains the model now, and the installer sets that up.** The gap was
a Python environment: adapter training is peft, bitsandbytes and a torch built
for the card, none of which a C++ program has any business reimplementing. So
the installer builds one -- a private virtual environment in Crucible's own
data folder, made from whatever Python the machine already has, removable by
deleting a folder. It cannot break a system package and cannot be broken by
one. Start training and the run actually runs: the page shows the phase, the
step count, the loss curve, what card it is on and how long is left, and Stop
works within a step.

It is several gigabytes -- about 3 GB down the wire and 7 GB on disk for the
CUDA stack -- so the size is printed before it starts, `--no-trainer` skips
it, and `crucible --install-trainer` does it afterwards, which is also the
repair command for a machine that had no Python at install time.
**Settings -> Training** shows what is installed, what it can train on, and
removes it.

Worth knowing where that goes, because it is not Crucible: about three fifths
is NVIDIA's own CUDA libraries, which any PyTorch install pulls in, and
PyTorch itself is another 1.6 GB. pip is told not to keep its download cache,
which would otherwise leave 2.7 GB in `~/.cache/pip` that removing the
environment would not reclaim -- the folder this promises to be removable by
deleting is now actually all of it.

**Which PyTorch, decided by the cards rather than pinned.** A torch wheel
carries kernels for a fixed list of architectures, and a card newer than the
list is not slow, it is unusable -- while `import torch` succeeds and
`cuda.is_available()` still says true. Pinning CUDA 12.4 cost an RTX 5060 Ti
on the machine this was built on: two cards worked, the third sat idle, and
nothing said so. The index now follows the newest compute capability present,
and the environment reports any card its torch has no kernels for.

A run is a child of the window that started it and ends with it, as a runtime
build does. The page says that rather than letting somebody close a window on
an hour of training.

Export: a fine-tune comes out as a GGUF at F16 or Q8_0, or as a Huggingface
model directory when llama.cpp's converter is not on the machine. The k-quants
need `llama-quantize`, which Crucible does not build yet, and the run says so
instead of silently producing something the recipe did not ask for.

Attaching a file trained elsewhere still works, and is still the right answer
for a model fine-tuned with unsloth or axolotl.

Smaller things: a learning rate reads as `1.0e-05` rather than `10.0e-06`; long
model paths are cut from the middle instead of running off the window; a
resizable window's corner grip is no longer ImGui's default blue.

## 0.6.0 (2026-09-27)


**Runtimes can arrive already built.** Compiling a backend on the machine that
will run it stays the fallback and stays correct, but for CUDA it cost four and
a half minutes and a multi-gigabyte toolkit that had to be installed first --
and that toolkit, not the minutes, is what stopped people. The release now
carries the same modules built from the same llama.cpp tag, and the app asks for
one by a name holding everything that has to match. The shipped CUDA module
links cudart statically, so it needs a driver and nothing else -- a 580-series
driver or newer, since it is built with CUDA 13; anything older compiles
locally as before. Install is never
disabled now: it used to switch off on a missing `nvcc`, which shut out exactly
the people a download is for.

**Runtimes list what they are.** Each one folds open to its modules -- the file,
its size, and which of them ggml actually loads. A CPU runtime is fourteen
modules, one per processor feature level, and runs one; nothing said so before.
Under the list is where they live, what they cost together, and a warning for
any built against a different llama.cpp.

**Fetching the source needs no git.** It takes the tarball with curl and tar,
which every platform has, and falls back to cloning. Anyone who installed from
a `.dmg`, a setup `.exe` or an AppImage used to hit "git is needed" on their
first GPU backend. Missing cmake is now reported before the button rather than
five minutes into a log.

**Closing the side menu keeps the dots.** It used to close completely, taking
the one picture of what the program is doing at the moment you most want it --
you close it to give a long cook the width. Closed is now a rail of the same
dots, each naming itself on hover.

**Keys.** Ctrl+1..4 for the views, Ctrl+, for Settings, and the open project in
the window title.

**A real icon.** The mark was shapes Crucible generated from its own control
points. It is a drawing now -- an ASCII flame -- and one script turns that file
into all four the program needs: the application icon, the Windows `.ico`, the
Linux menu icon, and the mark compiled into the binary. Rounded like the icons
either side of it in a dock, and the window hands it to the window manager, so
the taskbar and the alt-tab list stop showing a placeholder.

**Less to read.** The slash-command completion and its nine tests went with the
terminal interface they belonged to, along with a path elider nothing had
called since the top bar stopped printing paths. The icons moved into
`packaging/icons/`, the desktop entry in with the rest of the Linux packaging,
and the ignore list grew to cover what the packaging scripts leave behind.

## 0.5.5 (2026-09-27)

A pass over the whole window: less text, more room, and the small things that
were wrong every day.

**It says less.** Every panel had a paragraph under its heading explaining what
the panel was for, and none of them were read twice. They are gone or down to a
line. The controls and their names carry it now, and what genuinely needs
saying -- what a folder is being trusted with -- is two lines in the one dialog
that asks for consent.

**It is easier to read.** The reading measure came down from 110 characters to
90, which is where a paragraph and an eighty-column diff both sit comfortably.
Panels round their corners, the spacing is looser, and the scrollbars are thin
and dim instead of being the brightest thing on a near-black screen.

**The top bar is a name, not a path.** It was `Project: /home/you/code/…/thing`
plus a Change project button, taking half the bar to say what a window title
says in a word. It is now the folder's name, and clicking it is how you change
project. The path is the tooltip.

**An empty chat suggests something to type.** Three chips that fill the box
rather than sending, because the first thing anybody does with a suggestion is
edit it.

**Glitches.** The box you type in could grow a scrollbar of its own and swallow
the wheel -- it cannot now, at any window size or font scale. A long error in
the folder picker pushed Open and Cancel off the bottom of the dialog, leaving
no way to answer it but Escape. Model names no longer end mid-glyph at the edge
of the sidebar, and they no longer carry a `.gguf` that pushed the name out.
Scrolling back through a conversation that is still streaming now offers a
Jump to latest rather than either yanking you to the end or stranding you.

## 0.5.1 (2026-09-22)

**It opens on nothing.** Crucible used to pick a directory for you -- the
shell's working directory from a terminal, the most recent project from the
application menu -- and both were guesses. The menu one guessed wrong every
time the launcher handed over `/` or the home directory, and a window would
open asking to be trusted with somewhere nobody meant to work. Now the top bar
says **No Project**, the button beside it says **Open Project**, and the folder
question is asked when a folder is actually chosen. Chat, Cook and History wait
for one rather than pretending.

**Less text.** The runtimes page carried a sentence per backend explaining what
CUDA is for; it now lists the llama.cpp version it is built against and the tool
it needs, which is what you cannot work out by looking. The Create tab's Target
step lost the explanations under the method and the format -- the number beside
each method, what it needs against what the card has, is what decides between
them.

**Darker.** The panels were a step lighter at every level than they should have
been, which read as gray rather than as dark. The whole ladder moved down to
near-black.

## 0.5.0 (2026-09-21)

The release that makes Crucible a program you install rather than a checkout you
build.

**Create.** A new tab that fine-tunes an expert instead of asking you to find
one: a base model and a dataset browsed from Huggingface inside the app or
brought from your disk, QLoRA or LoRA, an estimate of what will fit on your card
before the run rather than forty minutes into it, and a seat on the roster at the
end. The recipe, the browsing and the estimate work today; the training run,
downloads, test bench and export are being built.

**One program.** The terminal interface is gone and `crucible` is the window.
FTXUI went with it; `crucible-gui` is no longer installed, and an uninstall
sweeps away one left over from an older install.

**Something to click.** The installers now leave an application, not just a
command: a bundle in Applications on macOS, a menu entry on Linux, Start Menu and
Desktop shortcuts on Windows, all pinnable. There are also downloads that need no
compiler at all: a `.dmg`, a setup `.exe` and an AppImage, built by CI from a tag.

**Knowing when to update.** One request a day to GitHub's releases API for a
version number, cached, off with a checkbox, and shown as a dot on the gear.
Nothing about the machine goes with it.

**Also:** display scaling follows the monitor the window is on, the Cook screen
carries the same token and context readout as Chat, the expert picker offers
models Crucible made alongside the ones on the disk, and the README is a page
rather than a book.
