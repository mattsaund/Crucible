#!/bin/bash
# Which prebuilt runtimes are on an earlier release already, and on which: the
# first job of runtimes.yml. It only asks and never changes anything, so it can
# be run here:
#
#   GITHUB_REPOSITORY=mattsaund/Crucible bash .github/scripts/runtime-have.sh
#
# Two modules made from the same recipe are the same module (runtime-recipe.sh),
# and each release has the note of a module's recipe beside the module. With
# LLAMA_TAG, for that llama.cpp rather than the one this checkout pins.
#
# Says for $GITHUB_OUTPUT where each one is, in one line of JSON. One that is
# nowhere is left out:
#   at={"cpu-linux-x64":"v1.7.1","metal-macos-arm64":"v1.7.1"}
set -euo pipefail
here="$(cd "$(dirname "$0")/.." && pwd)"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

# Three tries: when this fails, every module is built, for an hour and a half.
ask() {
    gh api "$@" < /dev/null || { sleep 5; gh api "$@" < /dev/null; } || { sleep 20; gh api "$@" < /dev/null; }
}

# "release name id" for every module and every note there is, first those in the
# staging draft, which is what next built when llama.cpp moved. Another draft
# is a release that never went out.
ask "repos/$GITHUB_REPOSITORY/releases?per_page=100" --jq '
    sort_by(.tag_name != "runtimes-staging")[]
    | select((.draft | not) or .tag_name == "runtimes-staging") | .tag_name as $tag
    | .assets[] | select(.state == "uploaded" and (.name | startswith("runtime-")))
    | "\($tag) \(.name) \(.id)"' > "$work/there"

at=""
while read -r platform runner backend; do
    eval "$(cd "$work" && bash "$here/scripts/runtime-recipe.sh" "$backend" "$platform" "$runner")"
    found=""
    while read -r tag name id; do
        [ "$name" = "$ASSET.recipe" ] && grep -q "^$tag $ASSET " "$work/there" || continue
        note="$(ask -H 'Accept: application/octet-stream' "repos/$GITHUB_REPOSITORY/releases/assets/$id" | tr -d '[:space:]')"
        if [ "$note" = "$RECIPE" ]; then found="$tag"; break; fi
    done < "$work/there"
    if [ -n "$found" ]; then
        at="$at${at:+,}\"$backend-$platform\":\"$found\""
        echo "$ASSET is on $found with the same recipe" >&2
    else
        echo "$ASSET is on no earlier release with this recipe: it is built" >&2
    fi
done < <(sed -nE 's/^ *- \{ platform: ([^,]+), +runs-on: ([^,]+), +backend: ([^ }]+) *\}$/\1 \2 \3/p' "$here/workflows/runtimes.yml")

echo "at={$at}" >> "${GITHUB_OUTPUT:-/dev/stdout}"
