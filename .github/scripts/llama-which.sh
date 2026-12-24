#!/bin/bash
# Which llama.cpp to publish as a runtime of its own, and for which Crucible:
# the first job of llama.yml. A script so that it can be run anywhere and
# looked at, since it only asks and never changes anything:
#
#   GITHUB_REPOSITORY=mattsaund/Crucible ON=schedule bash .github/scripts/llama-which.sh
#
# From the environment:
#   LLAMA_TAG    b13368 or v1.2.0; empty for llama.cpp's newest stable release
#   CRUCIBLE     v1.8.0; empty for the latest release
#   ON           schedule, or anything else for a run somebody asked for
#   GITHUB_SHA   the commit this runs from
#
# Prints for $GITHUB_OUTPUT: go (true or false), crucible, version, sha,
# llama_tag (a build's, b13368, whichever was asked for) and title. What it has
# to say to a person goes to stderr. What cannot be published is an error to
# whoever asked for it. The daily run passes over it, green: most days there is
# nothing new.
set -euo pipefail
ON="${ON:-}"
LLAMA_TAG="${LLAMA_TAG:-}"
CRUCIBLE="${CRUCIBLE:-}"
here="$(cd "$(dirname "$0")/.." && pwd)"

say() { echo "$*" >&2; }
stop() {
    if [ "$ON" = schedule ]; then
        say "nothing to publish: $*"
        echo "go=false"
        exit 0
    fi
    echo "::error::$*" >&2
    exit 1
}
# One file of a Crucible release's source, or nothing when it has no such file:
# gh prints what the server said about that as if it were the answer.
file_of() {
    local content
    content="$(gh api "repos/$GITHUB_REPOSITORY/contents/$1?ref=$sha" --jq .content 2> /dev/null)" || return 0
    base64 -d <<< "$content"
}

# --- which llama.cpp ---------------------------------------------------------
#
# llama.cpp tags every commit it builds, several a day, b and a number, and
# since December 2026 makes a stable release every week or two (v1.2.0) of one
# of them. The daily run follows those. The number is what orders two builds
# and what everything is named after, so a stable release is looked up by the
# commit the two tags share.
llama="https://github.com/ggml-org/llama.cpp.git"
if [ -z "$LLAMA_TAG" ]; then
    LLAMA_TAG="$(gh api repos/ggml-org/llama.cpp/releases/latest --jq .tag_name)"
fi
[[ "$LLAMA_TAG" =~ ^(b[0-9]+|v[0-9]+(\.[0-9]+)+)$ ]] || stop "$LLAMA_TAG is not a llama.cpp tag, like b13368 or v1.2.0"
# "name commit" for every tag: a tag made with a message is listed twice, the
# second time (^{}) with the commit it is on.
tags="$(git ls-remote --tags "$llama" | awk '
    { name = $2; sub(/^refs\/tags\//, "", name); deeper = sub(/\^\{\}$/, "", name)
      if (deeper || !(name in at)) at[name] = $1 }
    END { for (name in at) print name, at[name] }')"
commit="$(awk -v name="$LLAMA_TAG" '$1 == name { print $2 }' <<< "$tags")"
[ -n "$commit" ] || stop "llama.cpp has no tag $LLAMA_TAG"
llama_tag="$(awk -v at="$commit" '$2 == at && $1 ~ /^b[0-9]+$/ { print $1 }' <<< "$tags" | sort -V | tail -1)"
[ -n "$llama_tag" ] || stop "llama.cpp $LLAMA_TAG has no build of its own (a b tag on the same commit) yet"
stable="$(awk -v at="$commit" '$2 == at && $1 ~ /^v[0-9]+(\.[0-9]+)+$/ { print substr($1, 2) }' <<< "$tags" | sort -V | tail -1)"

# --- which Crucible ----------------------------------------------------------
crucible="$CRUCIBLE"
if [ -z "$crucible" ]; then
    crucible="$(gh release view --repo "$GITHUB_REPOSITORY" --json tagName --jq .tagName)"
fi
[[ "$crucible" =~ ^v[0-9] ]] || stop "$crucible is not a Crucible release"
version="${crucible#v}"
sha="$(gh api "repos/$GITHUB_REPOSITORY/commits/$crucible" --jq .sha)"
name="runtime-$version-$llama_tag"

# A release from before runtimes of their own has nothing to load one.
[ -n "$(file_of packaging/runtime/core.sh)" ] || stop "Crucible $crucible is older than runtimes of their own"
# What it bundles, or newer, needs no runtime of its own.
pins="$(file_of cmake/CrucibleDependencies.cmake)"
bundled="$(grep -m1 'CRUCIBLE_LLAMA_TAG' <<< "$pins" | sed -E 's/.*CRUCIBLE_LLAMA_TAG[[:space:]]+([^[:space:])]+).*/\1/')"
[[ "$bundled" =~ ^b[0-9]+$ ]] || stop "Crucible $crucible does not say which llama.cpp it bundles"
[ "${llama_tag#b}" -gt "${bundled#b}" ] || stop "Crucible $crucible already runs llama.cpp $bundled, and this is $llama_tag"

if [ "$ON" = schedule ]; then
    # One that crashes on somebody's card is gone back from by itself since
    # there is runtime/trial.hpp. For a Crucible from before it, publishing one
    # is a person's decision.
    [ -n "$(file_of src/runtime/trial.cpp)" ] \
        || stop "Crucible $crucible does not go back by itself from a runtime that crashes, so one for it is published by hand"

    # Out already, whole: as many files as runtimes.yml and llama.yml build.
    want=$(( $(grep -cE '^ *- \{ platform: .*backend:' "$here/workflows/runtimes.yml") \
             + $(grep -cE '^ *- \{ platform: [^,]*, *runs-on: [^,]*\}' "$here/workflows/llama.yml") ))
    have="$(gh release view "$name" --repo "$GITHUB_REPOSITORY" --json assets \
              --jq '[.assets[].name | select(endswith(".tar.gz"))] | length' 2> /dev/null || echo 0)"
    [ "$have" -lt "$want" ] || stop "$name is out, with all $want of its files"

    # Tried twice from this same commit and failed: it will not build tonight
    # either. What changes that is a patch (packaging/runtime/patches), which
    # is a new commit, or a newer llama.cpp. A night when GitHub had no machine
    # for a job says nothing about it, and is not counted: such a job has no
    # steps (again.sh).
    failed=0
    for run in $(gh api "repos/$GITHUB_REPOSITORY/actions/workflows/llama.yml/runs?head_sha=${GITHUB_SHA:-none}&status=failure&per_page=50" \
                   --jq '.workflow_runs[].id' 2> /dev/null || true); do
        ours="$(gh api "repos/$GITHUB_REPOSITORY/actions/runs/$run/jobs?per_page=100" \
                  --jq "[.jobs[] | select(.steps | length > 0)]
                        | if any(.conclusion != \"success\" and .conclusion != \"skipped\")
                          then map(select(.name | startswith(\"Crucible $version on $llama_tag \"))) | length
                          else 0 end" 2> /dev/null || echo 0)"
        [ "$ours" = 0 ] || failed=$((failed + 1))
    done
    if [ "$failed" -ge 2 ]; then
        echo "::warning::Crucible $version on llama.cpp $llama_tag failed $failed times from this commit. It needs a patch: packaging/runtime/patches/README.md" >&2
        stop "$name failed $failed times"
    fi
fi

title="llama.cpp ${stable:+$stable (}$llama_tag${stable:+)} for Crucible $version"
say "$title, which bundles $bundled"
echo "go=true"
echo "crucible=$crucible"
echo "version=$version"
echo "sha=$sha"
echo "llama_tag=$llama_tag"
echo "title=$title"
