#!/usr/bin/env bash
# Dispatches backports of merged edera/mainline pull requests again.
#
#   - Every mainline pull request labelled backport-waiting: something it was
#     waiting for may have landed on the LTS branch since.
#   - With --stale, also every open backport pull request GitHub can no
#     longer merge: a rebase of the LTS branch rewrote the history it was
#     built on, so it is prepared again from the new tip.
#
# Each one is a run of kernel-nightly.yml on the LTS branch with backport_pr
# set (lts-backport.yml). Needs GH_TOKEN with actions write and pull requests
# read, GITHUB_REPOSITORY, and SOURCE, TARGET and BACKPORT_PREFIX as
# lts-config.sh prints them.
#
# Usage: retry-backports.sh [--stale]
#
# With DISPATCHED_LIST set, also appends each dispatched number to that file.
#
# Nothing to retry is the usual case and exits 0.

set -euo pipefail

: "${SOURCE:?}" "${TARGET:?}" "${BACKPORT_PREFIX:?}"
PREFIX=$BACKPORT_PREFIX
R=$GITHUB_REPOSITORY

{
	gh pr list --repo "$R" --base "$SOURCE" --state merged --label backport-waiting \
		--limit 200 --json number -q '.[].number'
	if [ "${1:-}" = --stale ]; then
		gh pr list --repo "$R" --base "$TARGET" --state open --limit 200 \
			--json headRefName,mergeable \
			-q ".[] | select(.headRefName | startswith(\"$PREFIX\")) | select(.mergeable == \"CONFLICTING\") | .headRefName" |
			sed "s|^$PREFIX||"
	fi
} | { grep -xE '[0-9]+' || true; } | sort -un | while read -r n; do
	echo "Dispatching the backport of #$n"
	# For the reconciler: a conflict on this one is being rebuilt.
	[ -z "${DISPATCHED_LIST:-}" ] || echo "$n" >>"$DISPATCHED_LIST"
	gh workflow run kernel-nightly.yml --repo "$R" --ref "$TARGET" -f backport_pr="$n"
done
