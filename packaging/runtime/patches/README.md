# Patches for a Crucible already released

A runtime is the program itself, built from a release's own source with a newer
llama.cpp (`.github/workflows/llama.yml`). Now and then a newer llama.cpp
changes something that source calls, and it no longer builds, or it builds and
one of its tests fails. The fix goes on `next` like any other. Crucible 1.8.0
is out, though, and its source does not change.

A patch here brings that fix to it.

- `<version>/b<number>-<what>.patch`, as in `1.7.1/b12731-tool-choice.patch`,
  is applied to the source of that release when a llama.cpp from that build on
  is built into it. The number is the first llama.cpp with the change, so an
  older one is still built from the source as it was.
- It changes what the newer llama.cpp needs and nothing else. What people run
  is the release, with another llama.cpp in it.
- It is taken from `main`, beside the workflow, so it counts from the next run
  after it is there. The daily run gives up on a release and a llama.cpp that
  failed twice, and tries again once `main` has moved.

To make one, change the release's source and keep the difference:

```sh
git worktree add ../crucible-1.7.1 v1.7.1
# fix it there, build it with -DCRUCIBLE_LLAMA_TAG_OVERRIDE=b13368, run its tests
git -C ../crucible-1.7.1 diff > packaging/runtime/patches/1.7.1/b12731-tool-choice.patch
bash packaging/runtime/patch.sh 1.7.1 b13368 <another copy of that source>
```
