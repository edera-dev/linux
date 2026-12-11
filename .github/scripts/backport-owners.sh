#!/usr/bin/env bash
# Decides who owns a backport and who reviews it.
#
# The owner is the author of the mainline pull request, or, when a bot opened
# it, the first human author among its commits. The owner is assigned to the
# backport pull request, and to the mainline pull request while its backport
# waits or needs attention, so every open backport has a person on it.
#
# the LTS branch requires an approval from a code owner, so one code owner is
# always requested. A code owner who approved the mainline pull request has
# already reviewed the change and is asked first. Otherwise one is picked from
# CODEOWNERS by the pull request number, so the load spreads, and never the
# owner unless nobody else is listed. The patch authors are also asked, as
# before, though their approval only counts if they are code owners too.
#
# Usage:
#   backport-owners.sh <pr.json> <commits.json> <reviews.json> <CODEOWNERS>
#
# The JSON files are the REST responses for the pull request, its commits and
# its reviews. Prints one line per decision:
#
#   owner <login>       at most one
#   reviewer <login>    the code owner, at most one
#   request <login>     each other patch author, never repeating the above

set -euo pipefail

if [ $# -ne 4 ]; then
	echo "usage: $0 <pr.json> <commits.json> <reviews.json> <CODEOWNERS>" >&2
	exit 2
fi
pr=$1 codeowners=$4
# gh api --paginate writes one array per page; join them.
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
jq -s 'add // []' "$2" >"$work/commits.json"
jq -s 'add // []' "$3" >"$work/reviews.json"
commits=$work/commits.json reviews=$work/reviews.json

number=$(jq -r .number "$pr")
owner=$(jq -r 'select(.user.type == "User") | .user.login' "$pr")
[ -n "$owner" ] || owner=$(jq -r '[.[].author | select(.type? == "User") | .login][0] // empty' "$commits")

# Individual owners from CODEOWNERS, in file order, without duplicates.
# Teams (@org/team) cannot be requested one at a time, so they are skipped.
mapfile -t owners < <(grep -vE '^[[:space:]]*(#|$)' "$codeowners" |
	awk '{ for (i = 2; i <= NF; i++) print $i }' |
	grep -E '^@[A-Za-z0-9-]+$' | sed 's/^@//' | awk '!seen[tolower($0)]++')

is_owner() { # is_owner <login>
	local o
	for o in "${owners[@]}"; do [ "${o,,}" = "${1,,}" ] && return 0; done
	return 1
}

reviewer=
# Each reviewer's latest decisive review, oldest first: an approval that was
# later replaced by a request for changes does not count.
while read -r who; do
	if is_owner "$who" && [ "${who,,}" != "${owner,,}" ]; then reviewer=$who; break; fi
done < <(jq -r '[.[] | select(.state == "APPROVED" or .state == "CHANGES_REQUESTED" or .state == "DISMISSED")]
	| group_by(.user.login) | map(max_by(.submitted_at)) | sort_by(.submitted_at)
	| .[] | select(.state == "APPROVED") | .user.login' "$reviews")

if [ -z "$reviewer" ] && [ "${#owners[@]}" -gt 0 ]; then
	others=()
	for o in "${owners[@]}"; do [ "${o,,}" = "${owner,,}" ] || others+=("$o"); done
	if [ "${#others[@]}" -gt 0 ]; then
		reviewer=${others[$((number % ${#others[@]}))]}
	else
		reviewer=${owners[0]}
	fi
fi

[ -z "$owner" ] || echo "owner $owner"
[ -z "$reviewer" ] || echo "reviewer $reviewer"
jq -r '.[].author | select(.type? == "User") | .login' "$commits" | awk '!seen[tolower($0)]++' |
	while read -r who; do
		[ "${who,,}" = "${reviewer,,}" ] || echo "request $who"
	done
