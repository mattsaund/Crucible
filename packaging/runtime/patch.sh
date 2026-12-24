#!/bin/bash
# What a Crucible already released needs changed to be built with a newer
# llama.cpp, applied to its source: see patches/README.md.
#
#   patch.sh VERSION TAG SOURCE
#
# as in: patch.sh 1.7.1 b13368 ../crucible-1.7.1
#
# Every patch in patches/VERSION/ whose name says it is needed from that
# llama.cpp on, or from an earlier one, oldest first. One that does not apply
# is an error, and nothing is published.
set -euo pipefail
version="$1"
tag="$2"
source="$3"
here="$(cd "$(dirname "$0")" && pwd)"

[ -d "$here/patches/$version" ] || { echo "Crucible $version needs no patches"; exit 0; }
while IFS= read -r file; do
    from="${file#b}"
    from="${from%%-*}"
    if [ "$from" -gt "${tag#b}" ]; then
        echo "not needed before b$from: $file"
        continue
    fi
    echo "applying $file"
    # A checkout on Windows gives both this and what it changes that system's
    # line endings. Git compares as it stores them, without.
    tr -d '\r' < "$here/patches/$version/$file" | git -C "$source" apply --whitespace=nowarn -
done < <(cd "$here/patches/$version" && find . -name 'b*.patch' | sed 's|^\./||' | sort -V)
