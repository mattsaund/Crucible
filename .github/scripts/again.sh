#!/bin/bash
# Asks again for the jobs of a run that GitHub had no machine for: the one job
# of again.yml. A script so that it can be run anywhere and looked at. With
# DRY=1 it only says what it would do:
#
#   GITHUB_REPOSITORY=mattsaund/Crucible DRY=1 bash .github/scripts/again.sh RUN ATTEMPT
#
# Such a job is canceled without ever having been given a machine: no runner,
# and no steps. A run with a job that ended any other way is left alone, since
# asking again would only fail again, and somebody has to look at it.
set -euo pipefail
run="$1"
attempt="$2"
api="repos/$GITHUB_REPOSITORY/actions"

leave() { echo "run $run is left alone: $*"; exit 0; }

IFS=$'\t' read -r ended now workflow event branch < <(
    gh api "$api/runs/$run" --jq '[.conclusion // "running", .run_attempt, .workflow_id, .event, .head_branch] | @tsv')
[ "$now" = "$attempt" ] || leave "its attempt $now came after attempt $attempt"
# One that a newer push replaced, or that somebody stopped, ends as canceled.
[ "$ended" = failure ] || leave "it ended as $ended"

# An old run asked for again is the newest in its branch's queue, and
# build.yml lets only the newest live: it would take down the one a later push
# started.
newest="$(gh api -X GET "$api/workflows/$workflow/runs" -f branch="$branch" -f event="$event" -f per_page=1 \
            --jq '.workflow_runs[0].id')"
[ "$newest" = "$run" ] || leave "run $newest on $branch is newer"

jobs="$(gh api --paginate "$api/runs/$run/attempts/$attempt/jobs?per_page=100" --jq '
    .jobs[] | select(.conclusion != "success" and .conclusion != "skipped")
    | (if .conclusion == "cancelled" and (.runner_id // 0) == 0 and (.steps | length) == 0
       then "no machine" else "failed" end) + ": " + .name')"
[ -n "$jobs" ] || leave "none of its jobs failed"
echo "$jobs"
if grep -q '^failed: ' <<< "$jobs"; then leave "not only for want of a machine"; fi

if [ -n "${DRY:-}" ]; then
    echo "run $run would be asked for again"
    exit 0
fi
gh run rerun "$run" --repo "$GITHUB_REPOSITORY" --failed
echo "run $run is asked for again, after attempt $attempt"
