#!/usr/bin/env bash
# Tests for what happens to a backport after it is proposed:
#
#   - lts-config.sh: every LTS name follows from LTS_BRANCH alone, and a
#     malformed value stops the run instead of guessing;
#   - backport-owners.sh: the owner is a person, the reviewer is always a
#     code owner who can satisfy the branch rules, a mainline approver is
#     preferred, and nobody is asked twice;
#   - reconcile-backports.sh classify: each stuck backport is reported once,
#     under a key that stays the same while the problem lasts, and healthy
#     ones are not reported at all;
#   - linear-backport.sh against a fake Linear: only issues linked to the
#     mainline pull request are touched, a completed one is reopened while
#     its backport is open and completed when it merges.
#
# Run from anywhere: bash .github/scripts/tests/backport-lifecycle.test.sh
set -uo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
CONFIG="$HERE/../lts-config.sh"
OWNERS="$HERE/../backport-owners.sh"
RECONCILE="$HERE/../reconcile-backports.sh"
LINEAR="$HERE/../linear-backport.sh"

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

failures=0
ok() { echo "ok   $1"; }
bad() {
	echo "FAIL $1" >&2
	[ -z "${2:-}" ] || printf '     %s\n' "${2//$'\n'/$'\n'     }" >&2
	failures=$((failures + 1))
}
expect() { # expect <name> <got> <want>
	if [ "$2" = "$3" ]; then ok "$1"; else bad "$1" "got:"$'\n'"$2"$'\n'"want:"$'\n'"$3"; fi
}

# --- lts-config.sh -----------------------------------------------------------

expect "every name follows from LTS_BRANCH" \
	"$(LTS_BRANCH=edera/7.4-lts DEFAULT_BRANCH=edera/mainline bash "$CONFIG" | paste -sd'|' -)" \
	"SOURCE=edera/mainline|TARGET=edera/7.4-lts|TARGET_UPSTREAM_BRANCH=linux-7.4.y|LTS_KEY=7.4-lts|BACKPORT_PREFIX=backport/edera-7.4-lts/pr-|REBASE_PREFIX=rebase/edera-7.4-lts/"
expect "today's LTS keeps today's branch names" \
	"$(LTS_BRANCH=edera/6.18-lts DEFAULT_BRANCH=edera/mainline bash "$CONFIG" | grep -E '^(BACKPORT|REBASE)_PREFIX=' | paste -sd'|' -)" \
	"BACKPORT_PREFIX=backport/edera-6.18-lts/pr-|REBASE_PREFIX=rebase/edera-6.18-lts/"
for bad_value in "" edera/mainline 6.18-lts edera/6.18-lts/x " edera/6.18-lts "; do
	if LTS_BRANCH=$bad_value DEFAULT_BRANCH=edera/mainline bash "$CONFIG" >/dev/null 2>&1; then
		bad "LTS_BRANCH='$bad_value' is refused"
	else
		ok "LTS_BRANCH='$bad_value' is refused"
	fi
done
if LTS_BRANCH=edera/6.18-lts DEFAULT_BRANCH=edera/6.18-lts bash "$CONFIG" >/dev/null 2>&1; then
	bad "the LTS branch cannot be the default branch"
else
	ok "the LTS branch cannot be the default branch"
fi

# --- backport-owners.sh ------------------------------------------------------

cat >"$WORK/CODEOWNERS" <<'EOF'
# owners
* @alice @Bob @carol @edera-dev/kernel
EOF
pr() { printf '{"number": %s, "user": {"login": "%s", "type": "%s"}}\n' "$1" "$2" "$3" >"$WORK/pr.json"; }
commits() { # commits <login>...
	local who
	for who in "$@"; do printf '{"author": {"login": "%s", "type": "User"}}\n' "$who"; done | jq -s . >"$WORK/commits.json"
}
reviews() { # reviews <login>:<state>:<time>... (one page per argument, as --paginate writes)
	local r
	: >"$WORK/reviews.json"
	for r in "$@"; do
		IFS=: read -r who state t <<<"$r"
		printf '[{"user": {"login": "%s"}, "state": "%s", "submitted_at": "2026-12-0%sT00:00:00Z"}]\n' "$who" "$state" "$t" >>"$WORK/reviews.json"
	done
	[ $# -gt 0 ] || echo '[]' >"$WORK/reviews.json"
}
owners() { bash "$OWNERS" "$WORK/pr.json" "$WORK/commits.json" "$WORK/reviews.json" "$WORK/CODEOWNERS" 2>&1 | paste -sd'|' -; }

pr 7 dave User; commits dave; reviews bob:APPROVED:1
expect "a code owner who approved mainline reviews; the author owns it" "$(owners)" "owner dave|reviewer bob|request dave"

pr 7 dave User; commits dave; reviews mallory:APPROVED:1
expect "an approver who is not a code owner is not the reviewer" "$(owners)" "owner dave|reviewer Bob|request dave"

pr 9 alice User; commits alice; reviews
expect "with no approval the reviewer is picked from CODEOWNERS, never the owner" "$(owners)" "owner alice|reviewer carol|request alice"

pr 7 bob User; commits bob carol; reviews bob:APPROVED:1
expect "the owner is not their own reviewer; a reviewer is not also requested" "$(owners)" "owner bob|reviewer carol|request bob"

pr 7 dave User; commits dave; reviews bob:APPROVED:1 bob:CHANGES_REQUESTED:2 carol:APPROVED:3
expect "a later request for changes withdraws an approval" "$(owners)" "owner dave|reviewer carol|request dave"

pr 7 renovate Bot; commits erin; reviews
expect "a bot's pull request is owned by its first human author" "$(owners)" "owner erin|reviewer Bob|request erin"

printf '* @alice\n' >"$WORK/CODEOWNERS.solo"
pr 7 alice User; commits alice; reviews
expect "a sole code owner reviews their own backport" \
	"$(bash "$OWNERS" "$WORK/pr.json" "$WORK/commits.json" "$WORK/reviews.json" "$WORK/CODEOWNERS.solo" | paste -sd'|' -)" \
	"owner alice|reviewer alice"

# --- reconcile-backports.sh classify ---------------------------------------

NOW=$(date -u -d 2026-12-10T12:00:00Z +%s 2>/dev/null || date -u -j -f %Y-%m-%dT%H:%M:%SZ 2026-12-10T12:00:00Z +%s)
export NOW STALE_DAYS=3 SOURCE=edera/mainline TARGET=edera/7.4-lts BACKPORT_PREFIX=backport/edera-7.4-lts/pr-
S=$WORK/state
mkdir -p "$S"
bp() { # bp <n> <created> <review> <mergeable> <failing check or -> <auto-merge on: yes/no>
	jq -n --argjson n "$1" --arg c "$2" --arg r "$3" --arg m "$4" --arg f "$5" --arg a "$6" '{
		number: $n, title: "Backport", url: "https://github.com/o/r/pull/\($n)",
		headRefName: "backport/edera-7.4-lts/pr-\($n - 100)", createdAt: $c,
		reviewDecision: $r, mergeable: $m,
		statusCheckRollup: (if $f == "-" then [{context: "lts-backport/build", state: "SUCCESS"}]
			else [{context: $f, state: "FAILURE"}] end),
		assignees: (if $n == 101 or $n == 113 then [] else [{login: "dave"}] end), reviewRequests: [{login: "bob"}],
		autoMergeRequest: (if $a == "yes" then {} else null end)}'
}
mpr() { # mpr <n> <merged> <labels csv or -> <status line or -> <reason: true/false> [head]
	jq -n --argjson n "$1" --arg m "$2" --arg l "$3" --arg s "$4" --argjson r "$5" --arg h "${6:-dave/fix}" '{
		number: $n, title: "Fix \($n)", url: "https://github.com/o/r/pull/\($n)",
		author: {login: "dave"}, mergedAt: $m, headRefName: $h,
		labels: (if $l == "-" then [] else ($l | split(",") | map({name: .})) end),
		status: (if $s == "-" then null else $s end), reason: $r}'
}
{
	bp 101 2026-12-09T00:00:00Z REVIEW_REQUIRED MERGEABLE - yes  # fresh but unowned
	bp 102 2026-12-01T00:00:00Z REVIEW_REQUIRED MERGEABLE - yes  # unreviewed
	bp 103 2026-12-09T00:00:00Z REVIEW_REQUIRED CONFLICTING - no # conflict
	bp 104 2026-12-09T00:00:00Z APPROVED MERGEABLE e2e no        # failing, approved not merging
	bp 105 2026-12-01T00:00:00Z APPROVED MERGEABLE - yes         # approved, merging: nothing
	bp 113 2026-12-09T00:00:00Z REVIEW_REQUIRED MERGEABLE - yes  # owner named but not assignable
} | jq -s . >"$S/open.json"
jq -n '[
	{number: 120, url: "https://github.com/o/r/pull/120", headRefName: "backport/edera-7.4-lts/pr-10", mergedAt: null, closedAt: "2026-12-05T00:00:00Z"},
	{number: 121, url: "https://github.com/o/r/pull/121", headRefName: "backport/edera-7.4-lts/pr-11", mergedAt: null, closedAt: "2026-12-05T00:00:00Z"},
	{number: 122, url: "https://github.com/o/r/pull/122", headRefName: "backport/edera-7.4-lts/pr-12", mergedAt: null, closedAt: "2026-12-05T00:00:00Z"},
	{number: 123, url: "https://github.com/o/r/pull/123", headRefName: "backport/edera-7.4-lts/pr-12", mergedAt: "2026-12-06T00:00:00Z", closedAt: "2026-12-06T00:00:00Z"}
]' >"$S/closed.json"
{
	mpr 1 2026-12-09T00:00:00Z - "**Backport to \`edera/6.18-lts\`:** proposed in x" false        # healthy
	mpr 2 2026-12-09T00:00:00Z backport-needs-attention "**Backport:** needs attention: y" false # attention
	mpr 3 2026-12-01T00:00:00Z backport-waiting "**Backport:** waiting" false                     # waiting too long
	mpr 4 2026-12-09T00:00:00Z backport-waiting "**Backport:** waiting" false                     # waiting, recent: nothing
	mpr 5 2026-12-09T00:00:00Z no-backport "**Backport:** not needed" false                       # no reason
	mpr 6 2026-12-09T00:00:00Z no-backport "**Backport:** not needed" true                        # reason given: nothing
	mpr 7 2026-12-09T00:00:00Z - - false                                                          # never started
	mpr 8 2026-12-10T11:00:00Z - - false                                                          # merged an hour ago: nothing yet
	mpr 9 2026-12-01T00:00:00Z - - false rebase/edera-mainline/x                                  # a rebase: nothing
	mpr 10 2026-12-01T00:00:00Z - "**Backport:** proposed in y" false                             # closed, nothing replaced it
	mpr 11 2026-12-01T00:00:00Z - "**Backport:** waiting" false                                   # closed by the automation: nothing
	mpr 12 2026-12-01T00:00:00Z - "**Backport:** proposed in y" false                             # closed, then merged: nothing
	mpr 13 2026-12-09T00:00:00Z - "**Backport:** proposed in z" false                             # its backport is unassigned
	mpr 14 2026-12-09T00:00:00Z no-backport,backport-needs-attention "**Backport:** needs attention: no reason" true # reason added later
	mpr 15 2026-12-10T07:00:00Z - - false                                                         # merged 5 hours ago, may still be running
	mpr 16 2026-12-09T00:00:00Z no-backport,backport-needs-attention "**Backport:** needs attention: no reason" false # reported once, as noreason
} | jq -s 'map(if .number == 13 then . + {owner_line: true}
	elif .number == 3 then . + {owner_line: true, owner: "erin"}
	elif .number == 16 then . + {author: {login: "app/renovate"}}
	else . end)' >"$S/merged.json"

if REFRESHING="9 1 3" bash "$RECONCILE" classify "$S" "$WORK/refresh" 2>"$WORK/err"; then
	expect "a backport retry-backports.sh just dispatched is not dispatched again" \
		"$(cut -f2 "$WORK/refresh/dispatch.keys" | sort -n | paste -sd' ' -)" "7 14"
	expect "a conflict whose rebuild was just dispatched is being handled, not stuck" \
		"$(cut -f1 "$WORK/refresh/findings" | grep -E '^(conflict|refreshing):' | paste -sd' ' -)" "refreshing:103"
else
	bad "reconciler classify runs with REFRESHING" "$(cat "$WORK/err")"
fi

if bash "$RECONCILE" classify "$S" "$WORK/out" 2>"$WORK/err"; then
	expect "reconciler finds each stuck backport, and nothing healthy" "$(cut -f1 "$WORK/out/findings" | paste -sd' ' -)" \
		"approved:104 attention:2 closed:10 conflict:103 failing:104 justified:14 noreason:5 noreason:16 unassigned:113 unowned:101 unreviewed:102 unstarted:7 waiting:3"
	expect "never-started, justified and never-owned backports are queued for dispatch" \
		"$(cut -f2 "$WORK/out/dispatch.keys" | sort -n | paste -sd' ' -)" "1 7 14"
	line=$(awk -F'\t' '$1 == "unreviewed:102" { print $2 }' "$WORK/out/findings")
	case $line in
	*"waited 9 days"*"Owner @dave"*"@bob"*) ok "a finding names how long, the owner and the reviewer" ;;
	*) bad "a finding names how long, the owner and the reviewer" "$line" ;;
	esac
	line=$(awk -F'\t' '$1 == "failing:104" { print $2 }' "$WORK/out/findings")
	case $line in *"e2e"*) ok "a failing finding names the check" ;; *) bad "a failing finding names the check" "$line" ;; esac
else
	bad "reconciler classify runs" "$(cat "$WORK/err")"
fi

if bash "$RECONCILE" render "$WORK/out" https://run.example/1 https://audit.example/2 >"$WORK/issue.md" 2>"$WORK/err"; then
	section=$(awk '/^## Needs a decision/ { on = 1; next } /^## / { on = 0 } on && /^- /' "$WORK/issue.md")
	expect "each finding in a shared section is its own bullet" "$(grep -c . <<<"$section")" "6"
	bash "$RECONCILE" marker "$WORK/recorded" <"$WORK/issue.md" >/dev/null
	keys=$(paste -sd' ' "$WORK/recorded")
	expect "the issue records every key, handled ones included" "$keys" "$(cut -f1 "$WORK/out/findings" | sort -u | paste -sd' ' -)"
	if grep -q 'https://audit.example/2' "$WORK/issue.md"; then ok "the issue links the audit"; else bad "the issue links the audit"; fi
else
	bad "reconciler render runs" "$(cat "$WORK/err")"
fi

# plan, against what last night recorded.
plan() { # plan <before keys, space separated> [<before epoch>] -> sets $planned to a copy of out
	planned=$WORK/plan-$RANDOM
	cp -r "$WORK/out" "$planned"
	tr ' ' '\n' <<<"$1" | sed '/^$/d' >"$planned/before"
	bash "$RECONCILE" plan "$planned" "$planned/before" "${2:-0}" 2>"$WORK/err" || bad "reconciler plan runs" "$(cat "$WORK/err")"
}
plan ""
expect "a first night dispatches everything it handles" "$(paste -sd' ' "$planned/dispatch")" "1 7 14"
expect "a first night announces everything but what the workflow handles" "$(paste -sd' ' "$planned/new")" \
	"approved:104 attention:2 closed:10 conflict:103 failing:104 noreason:16 noreason:5 unassigned:113 unreviewed:102 waiting:3"
plan "approved:104 attention:2 unstarted:7 unowned:101"
expect "a handled finding still there the next night is announced as stuck, once" \
	"$(grep -E '^stuck-' "$planned/new" | paste -sd' ' -)" "stuck-unowned:101 stuck-unstarted:7"
if grep -q "^approved:104" "$planned/new"; then bad "a finding announced last night is not announced again"; else ok "a finding announced last night is not announced again"; fi
if grep -q "stuck-unstarted:7" "$planned/now"; then ok "the stuck key is recorded"; else bad "the stuck key is recorded"; fi
expect "a run a day later dispatches the unsettled ones again" "$(paste -sd' ' "$planned/dispatch")" "1 7 14"
plan "approved:104 attention:2 unstarted:7 unowned:101" "$((NOW - 3 * 3600))"
expect "a same-day re-run announces nothing as stuck" "$(grep -c '^stuck-' "$planned/new")" "0"
expect "a same-day re-run dispatches only what the previous run did not" "$(paste -sd' ' "$planned/dispatch")" "14"
plan "unstarted:7 stuck-unstarted:7 unowned:101"
expect "a finding announced as stuck waits for a person instead of another dispatch" "$(paste -sd' ' "$planned/dispatch")" "1 14"
plan "unstarted:7 stuck-unstarted:7 unowned:101" "$((NOW - 3 * 3600))"
if grep -qx "stuck-unstarted:7" "$planned/now"; then ok "a same-day run keeps a stuck key"; else bad "a same-day run keeps a stuck key"; fi
expect "a same-day run does not announce a stuck key again" "$(grep -c '^stuck-' "$planned/new")" "0"
expect "a stuck finding is not announced a second time" "$(grep -c '^stuck-unstarted:7$' "$planned/new")" "0"

marker_of() { # marker_of <issue body> -> "<epoch>|<keys>"
	local at
	at=$(printf '%s\n' "$1" | bash "$RECONCILE" marker "$WORK/marker-before")
	echo "$at|$(paste -sd' ' "$WORK/marker-before")"
}
keys64=$(printf 'approved:104\nunstarted:7\n' | base64 | tr -d '\n')
expect "the marker gives back the keys and the time" "$(marker_of "<!-- lts-reconcile-keys:$keys64 at:1796900000 -->
body")" "1796900000|approved:104 unstarted:7"
expect "a marker from before it carried the time reads as long ago" "$(marker_of "<!-- lts-reconcile-keys:$keys64 -->")" "0|approved:104 unstarted:7"
expect "no marker means no keys" "$(marker_of "just text")" "0|"
if grep -q "^<!-- lts-reconcile-keys:[A-Za-z0-9+/=]* at:$NOW -->$" "$WORK/issue.md"; then
	ok "the issue records when it was written"
else
	bad "the issue records when it was written" "$(head -n1 "$WORK/issue.md")"
fi

line=$(awk -F'\t' '$1 == "waiting:3" { print $2 }' "$WORK/out/findings")
case $line in *"Owner @erin."*) ok "a finding names the owner from the status comment" ;; *) bad "a finding names the owner from the status comment" "$line" ;; esac
line=$(awk -F'\t' '$1 == "noreason:16" { print $2 }' "$WORK/out/findings")
case $line in *"Owner unknown."*) ok "a bot author is never named as the owner" ;; *) bad "a bot author is never named as the owner" "$line" ;; esac

jq -n '[]' >"$S/open.json"; jq -n '[]' >"$S/closed.json"; jq -n '[]' >"$S/merged.json"
if bash "$RECONCILE" classify "$S" "$WORK/empty" 2>"$WORK/err"; then
	expect "nothing to reconcile writes empty lists" "$(cat "$WORK/empty/findings" "$WORK/empty/dispatch")" ""
else
	bad "reconciler classify runs on empty state" "$(cat "$WORK/err")"
fi

reason() { # reason <text with \r and \n escapes> <want: yes|no> <name>
	local got=no
	if printf '%b' "$1" | bash "$RECONCILE" has-reason; then got=yes; fi
	expect "$3" "$got" "$2"
}
reason 'Fixes a mainline-only path.\n\nNo backport: the code is not on the LTS kernel.\n' yes "a reason line counts"
reason 'NO BACKPORT: mainline only\r\n' yes "the reason rule ignores case and a carriage return"
reason 'No backport:\r\nthe reason on the next line\r\n' no "a reason on the next line does not count, CRLF or not"
reason 'No backport:   \n' no "an empty reason does not count"
reason 'We discussed no backport: maybe later\n' no "the phrase in the middle of a line does not count"

# --- linear-backport.sh ------------------------------------------------------

mkdir -p "$WORK/bin"
cat >"$WORK/bin/curl" <<'CURL'
#!/usr/bin/env bash
# Fake Linear: answers by the operation in the query, records mutations.
data=
while [ $# -gt 0 ]; do [ "$1" = --data ] && data=$2; shift; done
q=$(jq -r .query <<<"$data")
case $q in
*attachmentsForURL*)
	url=$(jq -r .variables.url <<<"$data")
	if [ "$url" = "$LINKED_URL" ]; then
		jq -n --arg t "$STATE" '{data: {attachmentsForURL: {nodes: [
			{issue: {id: "i1", identifier: "COR-1", state: {type: $t}, team: {states: {nodes: [
				{id: "s-backlog", type: "backlog", position: 0},
				{id: "s-review", type: "started", position: 2},
				{id: "s-progress", type: "started", position: 1},
				{id: "s-done", type: "completed", position: 3}]}}}},
			{issue: {id: "i1", identifier: "COR-1", state: {type: $t}, team: {states: {nodes: []}}}}]}}}'
	else
		echo '{"data": {"attachmentsForURL": {"nodes": []}}}'
	fi ;;
*issueUpdate*) echo "move $(jq -r .variables.s <<<"$data")" >>"$LOG"; echo '{"data": {"issueUpdate": {"success": true}}}' ;;
*commentCreate*) echo "comment" >>"$LOG"; echo '{"data": {"commentCreate": {"success": true}}}' ;;
*attachmentLinkURL*) echo "link $(jq -r .variables.url <<<"$data")" >>"$LOG"; echo '{"data": {"attachmentLinkURL": {"success": true}}}' ;;
*) echo "unexpected query" >&2; exit 1 ;;
esac
CURL
chmod +x "$WORK/bin/curl"
export LOG="$WORK/linear.log" LINKED_URL=https://github.com/o/r/pull/5 LINEAR_API_KEY=test
linear() { # linear <state> <mode> <mainline url> [backport url]
	: >"$LOG"
	STATE=$1 PATH="$WORK/bin:$PATH" bash "$LINEAR" "$2" "$3" "${4:-https://github.com/o/r/pull/55}" >/dev/null 2>"$WORK/err" ||
		bad "linear-backport.sh $2 runs" "$(cat "$WORK/err")"
	paste -sd'|' "$LOG"
}
expect "hold reopens a completed issue to its first started state" \
	"$(linear completed hold "$LINKED_URL")" "link https://github.com/o/r/pull/55|move s-progress|comment"
expect "hold leaves an open issue open, and only links the backport" \
	"$(linear started hold "$LINKED_URL")" "link https://github.com/o/r/pull/55"
expect "release completes an open issue" "$(linear started release "$LINKED_URL")" "move s-done|comment"
expect "release leaves a completed issue alone" "$(linear completed release "$LINKED_URL")" ""
expect "release leaves a canceled issue alone" "$(linear canceled release "$LINKED_URL")" ""
expect "hold with no backport yet reopens without linking anything" \
	"$(linear completed hold "$LINKED_URL" -)" "move s-progress|comment"
expect "release with no backport needed completes an open issue" "$(linear started release "$LINKED_URL" -)" "move s-done|comment"
expect "a pull request with no linked issue touches nothing" "$(linear completed hold https://github.com/o/r/pull/6)" ""
: >"$LOG"
if out=$(LINEAR_API_KEY='' PATH="$WORK/bin:$PATH" bash "$LINEAR" hold "$LINKED_URL" x 2>&1) && [ ! -s "$LOG" ]; then
	ok "without LINEAR_API_KEY it warns and does nothing"
else
	bad "without LINEAR_API_KEY it warns and does nothing" "$out"
fi

echo
if [ "$failures" -eq 0 ]; then echo "All backport lifecycle tests passed."; else echo "$failures backport lifecycle test(s) failed." >&2; fi
exit $((failures > 0))
