#!/usr/bin/env bash
# Keeps a mainline pull request's Linear issue open until its backport lands.
#
# A fix is not done when it merges into edera/mainline: it still has to reach
# the LTS branch. The issues are the ones Linear has linked to the mainline
# pull request (an attachment with the pull request's URL), so a key that is
# merely mentioned in the description is never touched.
#
#   linear-backport.sh hold <mainline-pr-url> <backport-pr-url or ->
#       Links the backport, when there is one, to each issue, and reopens any
#       that is already completed, with a comment saying what it waits for.
#       "-" is a backport that waits or needs attention and has no pull
#       request yet.
#   linear-backport.sh release <mainline-pr-url> <backport-pr-url or ->
#       Completes each issue that is still open, with a comment. "-" is a
#       fix settled as needing no backport.
#
# Needs SOURCE and TARGET as lts-config.sh prints them, and LINEAR_API_KEY.
# Without the key it warns and does nothing, as the Linear autotrack
# workflow does. A Linear failure is a warning, never a failed
# backport.

# GraphQL variables are written $name, so the queries are single-quoted.
# shellcheck disable=SC2016

set -euo pipefail

if [ $# -ne 3 ] || { [ "$1" != hold ] && [ "$1" != release ]; }; then
	echo "usage: $0 hold|release <mainline-pr-url> <backport-pr-url or ->" >&2
	exit 2
fi
mode=$1 mainline=$2 backport=$3
: "${SOURCE:?}" "${TARGET:?}"

if [ -z "${LINEAR_API_KEY:-}" ]; then
	echo "::warning::LINEAR_API_KEY is not set; Linear issues are not updated."
	exit 0
fi

gql() { # gql <query> [<variables json>]
	local body out vars=${2:-'{}'}
	body=$(jq -n --arg q "$1" --argjson v "$vars" '{query: $q, variables: $v}')
	if ! out=$(curl -sS --fail-with-body -X POST https://api.linear.app/graphql \
		-H "Authorization: $LINEAR_API_KEY" -H 'Content-Type: application/json' --data "$body"); then
		echo "::warning::Linear request failed: ${out:0:300}" >&2
		return 1
	fi
	if jq -e '.errors' <<<"$out" >/dev/null; then
		echo "::warning::Linear returned errors: $(jq -c .errors <<<"$out" | head -c 300)" >&2
		return 1
	fi
	printf '%s\n' "$out"
}

issues=$(gql 'query($url: String!) { attachmentsForURL(url: $url) { nodes { issue {
		id identifier state { type }
		team { states { nodes { id type position } } } } } } }' \
	"$(jq -n --arg url "$mainline" '{url: $url}')") || exit 0

jq -c '[.data.attachmentsForURL.nodes[].issue] | unique_by(.id) | .[]' <<<"$issues" |
	while read -r issue; do
		id=$(jq -r .id <<<"$issue")
		key=$(jq -r .identifier <<<"$issue")
		type=$(jq -r .state.type <<<"$issue")
		first_of() { jq -r --arg t "$1" '[.team.states.nodes[] | select(.type == $t)] | min_by(.position) | .id // empty' <<<"$issue"; }
		comment() {
			gql 'mutation($id: String!, $body: String!) { commentCreate(input: {issueId: $id, body: $body}) { success } }' \
				"$(jq -n --arg id "$id" --arg body "$1" '{id: $id, body: $body}')" >/dev/null || true
		}
		move() {
			gql 'mutation($id: String!, $s: String!) { issueUpdate(id: $id, input: {stateId: $s}) { success } }' \
				"$(jq -n --arg id "$id" --arg s "$1" '{id: $id, s: $s}')" >/dev/null
		}

		case $mode in
		hold)
			[ "$backport" = - ] ||
				gql 'mutation($id: String!, $url: String!, $title: String!) { attachmentLinkURL(issueId: $id, url: $url, title: $title) { success } }' \
				"$(jq -n --arg id "$id" --arg url "$backport" --arg title "Backport to ${TARGET#edera/}" '{id: $id, url: $url, title: $title}')" >/dev/null || true
			if [ "$type" = completed ]; then
				started=$(first_of started)
				if [ -n "$started" ] && move "$started"; then
					if [ "$backport" = - ]; then
						comment "Reopened: the fix is on $SOURCE but its backport to $TARGET has not been proposed yet; it is waiting or needs attention. This closes again when the backport merges."
					else
						comment "Reopened: the fix is on $SOURCE but its backport to $TARGET has not merged yet ($backport). This closes again when it does."
					fi
					echo "Reopened $key until $backport merges."
				fi
			else
				echo "$key stays open until $backport merges."
			fi ;;
		release)
			case $type in
			completed | canceled) echo "$key is already $type." ;;
			*)
				done_state=$(first_of completed)
				if [ -n "$done_state" ] && move "$done_state"; then
					if [ "$backport" = - ]; then
						comment "No backport to $TARGET is needed, so the fix is done. Whether it has shipped in a Protect release is tracked by the Protect release gate."
					else
						comment "The backport to $TARGET merged ($backport), so the fix is on every supported kernel branch. Whether it has shipped in a Protect release is tracked by the Protect release gate."
					fi
					echo "Completed $key."
				fi ;;
			esac ;;
		esac
	done
